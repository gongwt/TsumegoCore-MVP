#include "engine/katago_client.hpp"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <signal.h>
#include <unistd.h>
#if defined(__linux__)
#include <sys/prctl.h>
#endif
#endif

#include <boost/asio.hpp>
#include <boost/process/v2/default_launcher.hpp>
#include <boost/process/v2/process.hpp>
#include <boost/process/v2/start_dir.hpp>
#include <boost/process/v2/stdio.hpp>
#include <nlohmann/json.hpp>
#include <simdjson.h>

#include "engine/cancel_timing.hpp"
#include "engine/protocol_codec.hpp"
#include "engine/win_job_guard.hpp"
#ifndef _WIN32
#include "engine/parent_death_signal.hpp"
#endif

namespace tsumego::v1 {
namespace {

namespace net = boost::asio;
namespace process = boost::process::v2;
using Clock = std::chrono::steady_clock;
using Executor = net::any_io_executor;
using Strand = net::strand<net::any_io_executor>;
using Process = process::basic_process<Executor>;

constexpr std::size_t kNoSlot = static_cast<std::size_t>(-1);
constexpr std::size_t kStderrTailLines = 40;
constexpr std::size_t kStderrLineLimit = 2000;
constexpr std::size_t kMaxLineBytes = 64u * 1024u * 1024u;
constexpr std::size_t kMaxSamples = 100000;
constexpr std::chrono::milliseconds kKillDelay{200};
constexpr std::chrono::milliseconds kExitGrace{300};
constexpr std::string_view kVersionLine = "KataGo v";  // the start-up line that names the engine's version

// The start-up verdict is also guarded by a watchdog, so that a lost wake-up cannot hang Create().
constexpr std::chrono::milliseconds kStartWatchdogMargin{30000};

EngineError MakeError(const EngineErrorCode code, std::string message,
                      std::optional<std::string> query_id = std::nullopt,
                      std::optional<std::string> actual_rules = std::nullopt) {
    return EngineError{code, std::move(message), std::move(query_id), std::move(actual_rules)};
}

double Percentile95(std::vector<double> samples) {
    if (samples.empty()) {
        return 0.0;
    }
    const std::size_t index = samples.size() - 1U - samples.size() / 20U;
    std::nth_element(samples.begin(), samples.begin() + static_cast<std::ptrdiff_t>(index), samples.end());
    return samples[index];
}

double Largest(const std::vector<double>& samples) {
    double largest = 0.0;
    for (const double sample : samples) {
        largest = std::max(largest, sample);
    }
    return largest;
}

// The engine prefixes its stderr lines with "2026-12-05 12:54:29+0800: "; drop that.
std::string_view WithoutTimestamp(const std::string_view line) {
    if (line.size() < 24 || line[4] != '-' || line[7] != '-' || line[10] != ' ' || line[13] != ':' || line[16] != ':') {
        return line;
    }
    const std::size_t colon = line.find(": ", 20);
    return colon == std::string_view::npos ? line : line.substr(colon + 2);
}

KataGoResult CancelledBeforeDispatch() {
    KataGoResult result;
    result.no_results = true;
    result.was_cancelled = true;
    return result;
}

std::string PathText(const std::filesystem::path& path) {
    const std::u8string text = path.u8string();
    return std::string(reinterpret_cast<const char*>(text.data()), text.size());
}

// Cancelling a timer's waits does not fail in practice; the throwing overload is wrapped so that the
// engine strand never sees an exception from it.
void CancelTimer(net::steady_timer& timer) noexcept {
    try {
        timer.cancel();
    } catch (...) {
    }
}

std::string WireId(const char prefix, const std::uint64_t generation, const std::uint64_t sequence,
                   const std::string& caller_id) {
    std::string id(1, prefix);
    id += std::to_string(generation);
    id += '-';
    id += std::to_string(sequence);
    id += ':';
    id += caller_id;
    return id;
}

// Wakes the coroutines waiting on it. Every method is called on the engine strand.
class Signal {
public:
    explicit Signal(const Executor& executor) : timer_(executor) {}

    // Returns the timer's error: success once `when` has been reached, operation_aborted when woken.
    net::awaitable<boost::system::error_code> WaitUntil(const Clock::time_point when) {
        timer_.expires_at(when);
        co_return std::get<0>(co_await timer_.async_wait(net::as_tuple(net::use_awaitable)));
    }

    void Wake() {
        CancelTimer(timer_);
    }

private:
    net::steady_timer timer_;
};

// The caller's side of a request: its coroutine waits on the timer, which the engine strand cancels through
// the strand. The weak reference held by the request keeps the client from posting to a caller that is gone.
struct CallerWake {
    explicit CallerWake(Strand executor) : strand(std::move(executor)) {}
    Strand strand;
    std::shared_ptr<net::steady_timer> timer;
};

// One engine process with its three pipes. A new one is made for every generation.
struct Channel {
    explicit Channel(const Executor& executor) : stdin_(executor), stdout_(executor), stderr_(executor) {}
    net::writable_pipe stdin_;
    net::readable_pipe stdout_;
    net::readable_pipe stderr_;
    std::unique_ptr<Process> process;
    bool stdin_closed = false;
};

#ifdef _WIN32
// No console window flashes when the engine is started from a graphical or windowless host. The path type
// is the one Boost.Process is built with (see Spawn).
struct NoConsoleWindow {
    template <typename CmdLine>
    boost::system::error_code on_setup(process::windows::default_launcher& launcher, const process::filesystem::path&,
                                       CmdLine&&) const {
        launcher.creation_flags |= CREATE_NO_WINDOW;
        return {};
    }
};

// The engine reads and writes its standard streams the way a console program does: synchronously, through the
// C runtime. The pipes that Boost.Process makes for process_stdio are named pipes whose ends are all opened
// FILE_FLAG_OVERLAPPED, and a synchronous read on such a handle is not reliable. On the real engine (v1.18.2,
// CUDA, Windows) getline() on such a handle came back as end-of-file about once in every few hundred stopped
// searches, and the engine quit ("All cleaned up, quitting", exit code 0); other times a write never completed
// and it stopped answering. So the three pipes are made in Spawn instead: this process's ends overlapped, for
// Asio, and the engine's ends without the flag, as CreatePipe gives a console program.
struct EngineStreamEnds {
    HANDLE input = INVALID_HANDLE_VALUE;
    HANDLE output = INVALID_HANDLE_VALUE;
    HANDLE error = INVALID_HANDLE_VALUE;

    EngineStreamEnds() = default;
    EngineStreamEnds(const EngineStreamEnds&) = delete;
    EngineStreamEnds& operator=(const EngineStreamEnds&) = delete;

    // Closes whatever is still held: the ends of a launch that did not happen, or the engine's ends once
    // Boost.Process has passed them on and needs them no more.
    ~EngineStreamEnds() {
        Close(input);
        Close(output);
        Close(error);
    }

    // Another owner has taken this one: the destructor will not close it.
    static void HandOver(HANDLE& handle) {
        handle = INVALID_HANDLE_VALUE;
    }

    static void Close(HANDLE& handle) {
        if (handle != INVALID_HANDLE_VALUE) {
            ::CloseHandle(handle);
            handle = INVALID_HANDLE_VALUE;
        }
    }
};

// One named pipe. `parent_end` is for this process and overlapped; `engine_end` goes to the engine and is
// synchronous. `to_engine` says that this process writes and the engine reads. Engine strand only.
bool CreateEnginePipe(const bool to_engine, HANDLE& parent_end, HANDLE& engine_end, std::string& error) {
    // Process-wide and atomic: every client has an engine thread of its own, and two of them may be starting
    // engines at the same time.
    static std::atomic<unsigned> counter{0};
    const std::wstring name = L"\\\\.\\pipe\\tsumego-katago-" + std::to_wstring(::GetCurrentProcessId()) + L"-"
                              + std::to_wstring(counter.fetch_add(1, std::memory_order_relaxed));
    parent_end = ::CreateNamedPipeW(name.c_str(),
                                    (to_engine ? PIPE_ACCESS_OUTBOUND : PIPE_ACCESS_INBOUND) | FILE_FLAG_OVERLAPPED,
                                    PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_REJECT_REMOTE_CLIENTS, 1, 65536, 65536,
                                    0, nullptr);
    if (parent_end == INVALID_HANDLE_VALUE) {
        error = "cannot create the pipe to the engine (CreateNamedPipe, error " + std::to_string(::GetLastError()) + ")";
        return false;
    }
    engine_end = ::CreateFileW(name.c_str(), to_engine ? GENERIC_READ : GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0,
                               nullptr);
    if (engine_end == INVALID_HANDLE_VALUE) {
        error = "cannot open the engine's end of the pipe (CreateFile, error " + std::to_string(::GetLastError()) + ")";
        ::CloseHandle(parent_end);
        parent_end = INVALID_HANDLE_VALUE;
        return false;
    }
    return true;
}
#endif

} // namespace

// Everything the client does with the engines. The methods under "entry points" may be called from any
// thread; everything else runs on the engine strand.
struct KataGoClient::Core : std::enable_shared_from_this<Core> {
    enum class RequestState : std::uint8_t { kQueued, kRunning, kCancelling, kDraining, kClosed };
    enum class OutboundKind : std::uint8_t { kRequest, kTerminate, kClearCache };

    struct Request;
    using RequestPtr = std::shared_ptr<Request>;

    // Posted to the strand by request_stop(); it only delivers the wish to cancel.
    struct StopSink {
        Core* core;
        std::uint64_t sequence = 0;
        void operator()() const noexcept { core->DeliverStop(sequence, Clock::now()); }
    };

    struct Request {
        KataGoQuery query;  // carries the wire id once the request is dispatched
        std::string caller_id;
        std::uint64_t sequence = 0;
        std::int64_t expected_turn = 0;
        RequestState state = RequestState::kQueued;
        std::size_t slot = kNoSlot;
        std::uint64_t generation = 0;
        bool occupies_slot = false;
        bool voided = false;    // the rules warning settled it; it stays until its final package is drained
        bool settled = false;   // the outcome was delivered
        bool retired = false;   // removed from every table
        bool warmup = false;
        std::optional<Clock::time_point> t_enqueued;
        bool waited_in_queue = false;
        std::optional<std::uint32_t> queue_ms;
        std::optional<Clock::time_point> t_stop;
        std::optional<Clock::time_point> t_terminate_written;
        std::optional<Clock::time_point> t_final_arrived;  // set with the stop confirmation sample
        std::optional<Expected<KataGoResult, EngineError>> outcome;
        std::atomic<bool> delivered{false};  // `outcome` is stored: written on the strand, read by the caller
        std::optional<net::steady_timer> deadline;  // the queue timeout, then the cancel or drain timeout
        std::weak_ptr<CallerWake> wake;
        std::shared_ptr<Signal> done;               // warm-up requests only
        std::optional<std::stop_callback<StopSink>> stop_callback;
    };

    struct Outbound {
        OutboundKind kind;
        std::string text;                   // one JSON line, newline included
        std::shared_ptr<Request> request;   // kRequest and kTerminate
        std::string control_id;             // kTerminate and kClearCache
    };

    struct Slot {
        explicit Slot(const Executor& executor)
            : write_signal(executor), state_signal(executor), kill_timer(executor), exit_timer(executor) {}
        std::shared_ptr<Channel> channel;      // the current generation's process, if one was started
        std::uint64_t generation = 0;
        bool ready = false;                    // started, handshaken and taking requests
        bool faulted = false;                  // this generation failed
        bool permanently_failed = false;       // a start-up failure that a restart cannot cure
        bool exited = false;
        bool ready_seen = false;
        bool timed_out = false;
        int exit_code = 0;
        std::size_t active = 0;                // requests occupying an analysis slot of this process
        std::deque<Outbound> write_queue;      // FIFO; one writer at a time
        Signal write_signal;
        Signal state_signal;
        net::steady_timer kill_timer;
        net::steady_timer exit_timer;          // waits for the exit that explains a closed or failing pipe
        EngineErrorCode pending_fault_code = EngineErrorCode::kProcessCrashed;
        std::string pending_fault_message;     // raised when that exit does not report itself in time
        std::set<std::string> config_lines;    // "key = value" lines of the start-up banner
        std::string reported_version;
        std::deque<std::string> stderr_tail;
    };

    struct FinderContext {
        Core* core;
        std::size_t index;
        std::uint64_t generation;
    };

    explicit Core(KataGoClientOptions options)
        : options_(std::move(options)),
          io_(std::make_unique<net::io_context>()),
          strand_(std::in_place, net::make_strand(*io_)),
          work_(Executor(io_->get_executor())),
          idle_timer_(std::make_unique<net::steady_timer>(*strand_)) {
        for (std::uint32_t index = 0; index < options_.process_count; ++index) {
            slots_.push_back(std::make_unique<Slot>(*strand_));
        }
    }

    // ---- entry points for other threads --------------------------------------------------------------------------

    // The engine thread.
    void Run() {
        auto self = shared_from_this();
        try {
            net::post(*strand_, [self] { self->StartAll(); });
            io_->run();
        } catch (const std::exception& error) {
            // Nothing runs on the strand any more, so the state can be settled in place.
            AbortAll(std::string("the engine client's thread ended unexpectedly: ") + error.what());
        } catch (...) {
            AbortAll("the engine client's thread ended unexpectedly");
        }
        {
            // Nothing may be posted after this: the strand and the io_context are about to go away.
            std::lock_guard<std::mutex> lock(gate_);
            finished_ = true;
        }
        Cleanup();
    }

    [[nodiscard]] std::uint64_t NextSequence() { return sequence_.fetch_add(1, std::memory_order_relaxed); }

    // False once the client is closed; the request's outcome is then set to the error to return.
    bool Submit(const RequestPtr& request, const std::stop_token stop) {
        std::lock_guard<std::mutex> lock(gate_);
        if (closed_ || finished_) {
            return false;
        }
        net::post(*strand_, [self = shared_from_this(), request, stop] { self->SubmitOnStrand(request, stop); });
        return true;
    }

    void DeliverStop(const std::uint64_t sequence, const Clock::time_point requested) {
        std::lock_guard<std::mutex> lock(gate_);
        if (closed_ || finished_) {
            return;
        }
        net::post(*strand_, [self = shared_from_this(), sequence, requested] { self->OnStop(sequence, requested); });
    }

    void DeliverAbandon(const std::uint64_t sequence) {
        std::lock_guard<std::mutex> lock(gate_);
        if (closed_ || finished_) {
            return;
        }
        net::post(*strand_, [self = shared_from_this(), sequence] { self->OnAbandon(sequence); });
    }

    void PostClose() {
        std::lock_guard<std::mutex> lock(gate_);
        if (closed_ || finished_) {
            return;
        }
        closed_ = true;
        net::post(*strand_, [self = shared_from_this()] { self->BeginClose(); });
    }

    [[nodiscard]] KataGoClientStats Stats() const {
        std::lock_guard<std::mutex> lock(data_mutex_);
        KataGoClientStats stats = stats_;
        stats.dispatch_delays_ms_count = dispatch_samples_.size();
        stats.stop_confirm_delays_ms_count = confirm_samples_.size();
        stats.dispatch_delays_ms_p95 = Percentile95(dispatch_samples_);
        stats.stop_confirm_delays_ms_p95 = Percentile95(confirm_samples_);
        stats.dispatch_delays_ms_max = Largest(dispatch_samples_);
        stats.stop_confirm_delays_ms_max = Largest(confirm_samples_);
        stats.stop_handover_delays_ms_count = handover_samples_.size();
        stats.stop_handover_delays_ms_p95 = Percentile95(handover_samples_);
        stats.stop_handover_delays_ms_max = Largest(handover_samples_);
        stats.stop_to_caller_delays_ms_count = stop_to_caller_samples_.size();
        stats.stop_to_caller_delays_ms_p95 = Percentile95(stop_to_caller_samples_);
        stats.stop_to_caller_delays_ms_max = Largest(stop_to_caller_samples_);
        return stats;
    }

    [[nodiscard]] std::vector<std::uint64_t> ProcessIds() const {
        std::lock_guard<std::mutex> lock(data_mutex_);
        return pids_;
    }

    // Blocks the constructing thread until every process is ready or one of them failed to start.
    Expected<void, EngineError> WaitInitialStart() {
        std::unique_lock<std::mutex> lock(start_mutex_);
        const bool decided = start_cv_.wait_for(lock, options_.startup_timeout + kStartWatchdogMargin,
                                                [this] { return start_decided_; });
        if (!decided) {
            return tl::unexpected(MakeError(EngineErrorCode::kProcessCrashed, "the engines did not report start-up"));
        }
        if (start_error_.has_value()) {
            return tl::unexpected(*start_error_);
        }
        return {};
    }

    // Idempotent. Called on the engine thread after run() and again by the facade once that thread is joined.
    void Cleanup() {
        // Holders of executors go first: an executor must not outlive its io_context.
        slots_.clear();
        idle_timer_.reset();
        work_.reset();
        strand_.reset();
        io_.reset();
#ifdef _WIN32
        job_.reset();  // closes the job: whatever is still in it is terminated
#endif
    }

    // ---- statistics -------------------------------------------------------------------------------------------

    template <typename Fn>
    void Stat(Fn&& fn) {
        std::lock_guard<std::mutex> lock(data_mutex_);
        fn(stats_);
    }

    void Sample(std::vector<double>& samples, const Clock::duration duration) {
        std::lock_guard<std::mutex> lock(data_mutex_);
        if (samples.size() < kMaxSamples) {
            samples.push_back(engine_detail::Milliseconds(duration));
        }
    }

    // The second half of the stop confirmation, on the caller's side, once its coroutine resumes with the
    // result: what this host spent after the final package arrived (parsing, delivery, the waking of the
    // caller), and the whole of the time from the terminate being written. A request that was never stopped
    // leaves no sample; neither does one whose caller abandoned it.
    void RecordHandover(const RequestPtr& request) {
        if (!request->t_final_arrived.has_value()) {
            return;
        }
        const Clock::time_point resumed = Clock::now();
        Sample(handover_samples_, resumed - *request->t_final_arrived);
        Sample(stop_to_caller_samples_, resumed - *request->t_terminate_written);
    }

    // The load figures of the statistics follow every change of the queue or the in-flight count.
    void RefreshLoads() {
        Stat([&](KataGoClientStats& stats) {
            stats.in_flight = in_flight_;
            stats.queued = queue_.size();
        });
    }

    // ---- starting and restarting -------------------------------------------------------------------------------

    void StartAll() {
        for (std::size_t index = 0; index < slots_.size(); ++index) {
            LaunchSlot(index, std::chrono::milliseconds(0));
        }
    }

    // Starts generation + 1 of the slot once `delay` has passed.
    void LaunchSlot(const std::size_t index, const std::chrono::milliseconds delay) {
        net::co_spawn(*strand_, Launch(shared_from_this(), index, delay), net::detached);
    }

    static std::chrono::milliseconds Backoff(const std::uint64_t faults) {
        const unsigned shifts = static_cast<unsigned>(std::min<std::uint64_t>(faults, 6));
        return std::min(std::chrono::milliseconds(50) * (1 << shifts), std::chrono::milliseconds(3200));
    }

    bool Spawn(Channel& channel, std::string& error) {
        const std::filesystem::path directory = options_.working_directory.empty()
                                                    ? options_.executable.parent_path()
                                                    : options_.working_directory;
        // Boost.Process takes boost::filesystem paths unless it is built for std::filesystem.
        const boost::filesystem::path executable(options_.executable.native());
        const boost::filesystem::path start_directory(directory.native());
        try {
#ifdef _WIN32
            // Pipes of our own making (see CreateEnginePipe). A parent end belongs to the channel's pipe from
            // its assign on and is let go of right there, one at a time: should a later assign throw, the ends
            // taken already are nobody's to close a second time. The engine's ends are closed once the process
            // has inherited them.
            EngineStreamEnds engine_ends;
            EngineStreamEnds parent_ends;
            if (!CreateEnginePipe(true, parent_ends.input, engine_ends.input, error)
                || !CreateEnginePipe(false, parent_ends.output, engine_ends.output, error)
                || !CreateEnginePipe(false, parent_ends.error, engine_ends.error, error)) {
                return false;
            }
            channel.stdin_.assign(parent_ends.input);
            EngineStreamEnds::HandOver(parent_ends.input);
            channel.stdout_.assign(parent_ends.output);
            EngineStreamEnds::HandOver(parent_ends.output);
            channel.stderr_.assign(parent_ends.error);
            EngineStreamEnds::HandOver(parent_ends.error);
            if (!job_.has_value()) {
                job_.emplace();
            }
            // Job must exist before CreateProcess: JobOnCreate puts the engine in it atomically at creation,
            // so neither the engine nor a process it spawns immediately can run outside the job (K14).
            if (!job_->Create(error)) {
                return false;
            }
            channel.process = std::make_unique<Process>(
                *strand_, executable, options_.arguments,
                process::process_stdio{engine_ends.input, engine_ends.output, engine_ends.error},
                process::process_start_dir(start_directory), NoConsoleWindow{},
                JobOnCreate{job_->native_handle()});
#else
            // Boost.Process's fork notice is off here, and in everything that links this library: a child
            // forked while another thread holds asio's process-wide signal lock would never reach exec. The
            // switch is the PUBLIC compile definition of tsumego_engine_client in CMakeLists.txt, and it has
            // to stay with the target: other translation units of a program (the mock engine starts a helper
            // process) instantiate the same header-only launcher and must agree on it.
            channel.process = std::make_unique<Process>(
                *strand_, executable, options_.arguments,
                process::process_stdio{channel.stdin_, channel.stdout_, channel.stderr_},
                process::process_start_dir(start_directory), ParentDeathSignalOnLinux{});
#endif
        } catch (const boost::system::system_error& e) {
            error = e.what();
            return false;
        }
#ifdef _WIN32
        BOOL in_job = FALSE;
        const HANDLE job_handle = static_cast<HANDLE>(job_->native_handle());
        if (job_handle == nullptr || channel.process == nullptr
            || !::IsProcessInJob(channel.process->native_handle(), job_handle, &in_job) || !in_job) {
            error = "engine process is not in its managed Job Object after atomic creation";
            if (channel.process != nullptr) {
                const HANDLE proc = channel.process->native_handle();
                if (proc != nullptr) {
                    ::TerminateProcess(proc, 1);
                    ::WaitForSingleObject(proc, 5000);
                }
                channel.process.reset();
            }
            return false;
        }
#endif
        return true;
    }

    static net::awaitable<void> Launch(std::shared_ptr<Core> self, const std::size_t index,
                                       const std::chrono::milliseconds delay) {
        Slot& slot = *self->slots_[index];
        if (self->closing_) {
            self->MaybeClosed();
            co_return;
        }
        if (delay > std::chrono::milliseconds(0)) {
            net::steady_timer timer((*self->strand_));
            timer.expires_after(delay);
            co_await timer.async_wait(net::as_tuple(net::use_awaitable));
            if (self->closing_) {
                self->MaybeClosed();
                co_return;
            }
        }
        auto channel = std::make_shared<Channel>((*self->strand_));
        std::string spawn_error;
        if (!self->Spawn(*channel, spawn_error)) {
            self->LaunchFailed(index, EngineErrorCode::kProcessCrashed, "cannot start the engine: " + spawn_error,
                               true);
            co_return;
        }
        const std::uint64_t generation = ++self->generation_counter_;
        slot.channel = channel;
        slot.generation = generation;
        slot.ready = false;
        slot.faulted = false;
        slot.permanently_failed = false;
        slot.exited = false;
        slot.ready_seen = false;
        slot.timed_out = false;
        slot.exit_code = 0;
        slot.active = 0;
        slot.write_queue.clear();
        slot.config_lines.clear();
        slot.reported_version.clear();
        slot.stderr_tail.clear();
        self->Stat([](KataGoClientStats& stats) { ++stats.generations_started; });
        net::co_spawn((*self->strand_), WatchExit(self, channel, index, generation), net::detached);
        net::co_spawn((*self->strand_), ReadStream(self, channel, index, generation, false), net::detached);
        net::co_spawn((*self->strand_), ReadStream(self, channel, index, generation, true), net::detached);
        net::co_spawn((*self->strand_), WriteLoop(self, channel, index, generation), net::detached);
        self->UpdatePids();

        // Start-up handshake: wait for the ready line, the exit, a fault or the timeout.
        const Clock::time_point deadline = Clock::now() + self->options_.startup_timeout;
        while (!slot.ready_seen && !slot.exited && !slot.faulted && !self->closing_) {
            const boost::system::error_code wait = co_await slot.state_signal.WaitUntil(deadline);
            if (!wait) {
                slot.timed_out = true;
                break;
            }
        }
        if (self->closing_) {
            self->MaybeClosed();
            co_return;
        }
        if (slot.faulted) {
            co_return;  // handled where the fault was seen
        }
        if (slot.exited) {
            self->LaunchFailed(index, EngineErrorCode::kProcessCrashed,
                               "the engine exited with code " + std::to_string(slot.exit_code) + " during start-up",
                               true);
            co_return;
        }
        if (slot.timed_out) {
            self->LaunchFailed(index, EngineErrorCode::kProcessCrashed,
                               "the engine was not ready within "
                                   + std::to_string(self->options_.startup_timeout.count()) + " ms",
                               true);
            co_return;
        }
        if (!self->options_.expected_version.empty() && slot.reported_version != self->options_.expected_version) {
            self->LaunchFailed(index, EngineErrorCode::kProtocolError,
                               "the engine reports KataGo v" + slot.reported_version + ", expected v"
                                   + self->options_.expected_version,
                               false);
            co_return;
        }
        for (const std::string& required : self->options_.required_config_lines) {
            if (slot.config_lines.find(required) == slot.config_lines.end()) {
                self->LaunchFailed(index, EngineErrorCode::kProtocolError,
                                   "the engine's start-up banner does not state '" + required + "'", false);
                co_return;
            }
        }
        if (self->options_.warmup_query.has_value()) {
            auto request = std::make_shared<Request>();
            request->warmup = true;
            request->caller_id = "warm-up";
            request->query = *self->options_.warmup_query;
            request->sequence = self->NextSequence();
            request->done = std::make_shared<Signal>((*self->strand_));
            if (self->SendTo(request, index)) {
                while (!request->settled) {
                    co_await request->done->WaitUntil(Clock::time_point::max());
                }
            }
            if (!request->outcome.has_value() || !request->outcome->has_value()) {
                if (slot.faulted) {
                    co_return;  // the warm-up failure was a fault, already handled
                }
                self->LaunchFailed(index, EngineErrorCode::kProcessCrashed,
                                   "the warm-up query failed: " + Describe(*request), true);
                co_return;
            }
            if (slot.faulted || slot.generation != generation || self->closing_) {
                self->MaybeClosed();
                co_return;
            }
            self->Stat([](KataGoClientStats& stats) { ++stats.warmups_completed; });
        }
        slot.ready = true;
        self->UpdatePids();
        self->Verdict(std::nullopt);
        self->Dispatch();
    }

    // A generation that cannot take requests, seen during start-up. `restartable` false leaves the slot
    // failed for good: a restart would fail the same way.
    void LaunchFailed(const std::size_t index, const EngineErrorCode code, const std::string& message,
                      const bool restartable) {
        Slot& slot = *slots_[index];
        slot.faulted = true;
        slot.ready = false;
        ++consecutive_faults_;
        Stat([](KataGoClientStats& stats) { ++stats.generation_faults; });
        const std::string detail = message + StderrTail(slot);
        Verdict(MakeError(code, detail));
        StopProcess(index, kKillDelay, true);
        UpdatePids();
        if (closing_) {
            MaybeClosed();
            return;
        }
        if (restartable) {
            LaunchSlot(index, Backoff(consecutive_faults_));
        } else {
            slot.permanently_failed = true;
        }
        // Queued requests may fit another process; if none is left that can ever start, they fail here.
        FailIfBroken(detail);
        Dispatch();
    }

    static net::awaitable<void> WatchExit(std::shared_ptr<Core> self, std::shared_ptr<Channel> channel,
                                          const std::size_t index, const std::uint64_t generation) {
        const auto [ec, code] = co_await channel->process->async_wait(net::as_tuple(net::use_awaitable));
        self->OnExit(index, generation, ec ? -1 : code);
    }

    // When no process can take requests any more and none will be restarted, the queue is failed for good.
    // The client is closing or broken: record measured wait if still queued.
    static std::uint32_t ElapsedQueueMs(const Clock::time_point start, const Clock::time_point end) noexcept {
        if (end <= start) {
            return 0U;
        }
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(end - start).count();
        return (ms <= 0) ? 0U : static_cast<std::uint32_t>(ms);
    }

    void FailIfBroken(const std::string& reason) {
        if (broken_) {
            return;
        }
        const bool hopeless = std::all_of(slots_.begin(), slots_.end(), [](const auto& slot) {
            return slot->permanently_failed;
        });
        if (!hopeless) {
            return;
        }
        broken_ = true;
        const Clock::time_point now = Clock::now();
        while (!queue_.empty()) {
            const RequestPtr request = queue_.front();
            queue_.pop_front();
            if (request->t_enqueued.has_value() && !request->queue_ms.has_value()) {
                request->queue_ms = ElapsedQueueMs(*request->t_enqueued, now);
            }
            Complete(request, MakeError(EngineErrorCode::kProtocolError, "the engine cannot start: " + reason));
        }
    }

    // ---- pipes ---------------------------------------------------------------------------------------------------

    static net::awaitable<void> ReadStream(std::shared_ptr<Core> self, std::shared_ptr<Channel> channel,
                                           const std::size_t index, const std::uint64_t generation, const bool is_stderr) {
        net::readable_pipe& pipe = is_stderr ? channel->stderr_ : channel->stdout_;
        std::string buffer;
        for (;;) {
            const auto [ec, n] = co_await net::async_read_until(pipe, net::dynamic_buffer(buffer, kMaxLineBytes + 2U), '\n',
                                                                net::as_tuple(net::use_awaitable));
            // Taken before anything else is done with the line: the stop confirmation latency ends when the
            // final package has arrived, not when this host has parsed it.
            const Clock::time_point received = Clock::now();
            // Enforce the payload limit before dispatch, allowing a CRLF terminator.
            if ((ec == net::error::not_found) || (n > kMaxLineBytes + 1U && buffer[n - 2U] != '\r')) {
                self->Fault(index, generation, EngineErrorCode::kReadFailed, "an engine line exceeds 64 MiB");
                co_return;
            }
            if (n > 0) {
                std::string_view line(buffer.data(), n);
                if (line.back() == '\n') {
                    line.remove_suffix(1);
                }
                if (!line.empty() && line.back() == '\r') {
                    line.remove_suffix(1);
                }
                if (!line.empty()) {
                    if (is_stderr) {
                        self->OnStderrLine(index, generation, line);
                    } else {
                        self->OnStdoutLine(index, generation, line, received);
                    }
                }
                buffer.erase(0, n);
            }
            if (ec) {
                if (!is_stderr) {
                    self->OnStdoutClosed(index, generation, ec);
                }
                co_return;
            }
        }
    }

    // The only writer of a generation: the queue is FIFO and one async_write runs at a time.
    static net::awaitable<void> WriteLoop(std::shared_ptr<Core> self, std::shared_ptr<Channel> channel,
                                          const std::size_t index, const std::uint64_t generation) {
        Slot& slot = *self->slots_[index];
        for (;;) {
            while (slot.write_queue.empty()) {
                if (slot.generation != generation || channel->stdin_closed) {
                    co_return;
                }
                co_await slot.write_signal.WaitUntil(Clock::time_point::max());
            }
            if (slot.generation != generation || channel->stdin_closed) {
                co_return;
            }
            // Taken out of the queue before the write: a generation that is replaced while the write is under
            // way must not remove the first line of its successor when the write ends.
            Outbound item = std::move(slot.write_queue.front());
            slot.write_queue.pop_front();
            const auto [ec, written] = co_await net::async_write(channel->stdin_, net::buffer(item.text),
                                                                 net::as_tuple(net::use_awaitable));
            if (slot.generation != generation) {
                co_return;
            }
            if (ec || written != item.text.size()) {
                self->ReportUnreachable(index, generation, EngineErrorCode::kWriteFailed,
                                        "cannot write to the engine's stdin: " + ec.message());
                co_return;
            }
            self->OnWritten(index, generation, item);
        }
    }

    // ---- what the engine reports -------------------------------------------------------------------------------

    void OnStderrLine(const std::size_t index, const std::uint64_t generation, const std::string_view line) {
        Slot& slot = *slots_[index];
        if (slot.generation != generation) {
            return;
        }
        slot.stderr_tail.push_back(std::string(line.substr(0, kStderrLineLimit)));
        if (slot.stderr_tail.size() > kStderrTailLines) {
            slot.stderr_tail.pop_front();
        }
        const std::string_view text = WithoutTimestamp(line);
        if (slot.reported_version.empty() && text.starts_with(kVersionLine)) {
            slot.reported_version = std::string(text.substr(kVersionLine.size()));
        }
        if (text.find(options_.ready_marker) != std::string_view::npos) {
            slot.ready_seen = true;
        }
        // The banner lists the configuration as "key = value"; keys start with a lower-case letter.
        if (!text.empty() && text.front() >= 'a' && text.front() <= 'z' && text.find(" = ") != std::string_view::npos) {
            slot.config_lines.insert(std::string(text));
        }
        slot.state_signal.Wake();
    }

    static const KataGoQuery* FindQuery(void* context, const std::string_view id) {
        const FinderContext& finder = *static_cast<FinderContext*>(context);
        return finder.core->FindOnStrand(finder.index, finder.generation, id);
    }

    const KataGoQuery* FindOnStrand(const std::size_t index, const std::uint64_t generation,
                                    const std::string_view id) const {
        const auto found = table_.find(id);
        if (found == table_.end()) {
            return nullptr;
        }
        const Request& request = *found->second;
        if (request.slot != index || request.generation != generation) {
            return nullptr;
        }
        return &request.query;
    }

    // `received` is when the line had arrived in full; it is what the latency samples are timed against.
    void OnStdoutLine(const std::size_t index, const std::uint64_t generation, const std::string_view line,
                      const Clock::time_point received) {
        Slot& slot = *slots_[index];
        if (slot.generation != generation || slot.faulted || closing_) {
            // A stopped generation may still have lines in the pipe; they belong to no request any more.
            Stat([](KataGoClientStats& stats) { ++stats.stale_lines_dropped; });
            return;
        }
        scratch_.assign(line);
        scratch_.append(simdjson::SIMDJSON_PADDING, '\0');
        FinderContext finder{this, index, generation};
        auto parsed = ParseKataGoLine(parser_, std::string_view(scratch_.data(), line.size()), scratch_.size(),
                                      &finder, FindQuery);
        if (parsed.has_value()) {
            if (parsed->is_control_echo) {
                Stat([](KataGoClientStats& stats) { ++stats.control_echoes; });
                OnControlEcho(parsed->id);
                return;
            }
            const auto found = table_.find(parsed->id);
            if (found == table_.end()) {
                return;
            }
            OnPackage(found->second, std::move(*parsed), received);
            return;
        }
        const EngineError& error = parsed.error();
        if (error.code == EngineErrorCode::kReadFailed) {
            Fault(index, generation, EngineErrorCode::kReadFailed, "cannot parse an engine line: " + error.message);
            return;
        }
        if (error.code == EngineErrorCode::kRulesOverridden) {
            OnRulesWarning(error);
            return;
        }
        if (error.query_id.has_value()) {
            OnPerIdError(error);
            return;
        }
        // An error that names no request is a failure of the whole process.
        Stat([](KataGoClientStats& stats) { ++stats.unattributed_errors; });
        Fault(index, generation, EngineErrorCode::kProtocolError, "engine error without id: " + error.message);
    }

    void OnStdoutClosed(const std::size_t index, const std::uint64_t generation, const boost::system::error_code ec) {
        // A pipe that ends while the process has not been reported as exited: its exit, usually seen at the
        // same moment, says why, and names the engine's exit code.
        const EngineErrorCode code =
            (ec == net::error::eof || ec == net::error::broken_pipe) ? EngineErrorCode::kProcessCrashed : EngineErrorCode::kReadFailed;
        ReportUnreachable(index, generation, code, "the engine's output ended: " + ec.message());
    }

    // The process cannot be reached any more, through a pipe that ended or a write that failed. The fault is
    // raised as soon as the exit is known, which is nearly always a moment later, or after kExitGrace when
    // the exit does not report itself.
    void ReportUnreachable(const std::size_t index, const std::uint64_t generation, const EngineErrorCode code,
                           std::string message) {
        Slot& slot = *slots_[index];
        if (slot.generation != generation || slot.faulted || slot.exited || closing_) {
            return;
        }
        slot.pending_fault_code = code;
        slot.pending_fault_message = std::move(message);
        CancelTimer(slot.exit_timer);
        slot.exit_timer.expires_after(kExitGrace);
        slot.exit_timer.async_wait([self = shared_from_this(), index, generation](const boost::system::error_code& ec) {
            if (!ec) {
                self->RaisePendingFault(index, generation);
            }
        });
    }

    void RaisePendingFault(const std::size_t index, const std::uint64_t generation) {
        Slot& slot = *slots_[index];
        if (slot.generation != generation || slot.faulted || slot.exited || closing_) {
            return;
        }
        Fault(index, generation, slot.pending_fault_code, slot.pending_fault_message);
    }

    // A control echo only records that the command arrived; it never finishes anything.
    void OnControlEcho(const std::string_view control_id) {
        const auto pending = pending_control_.find(control_id);
        if (pending == pending_control_.end()) {
            return;  // a clear_cache echo, or the terminate of a request that is gone
        }
        const std::string wire_id = pending->second;
        pending_control_.erase(pending);
        const auto found = table_.find(wire_id);
        if (found != table_.end() && found->second->state == RequestState::kCancelling) {
            found->second->state = RequestState::kDraining;
        }
    }

    // An analysis package of a request this generation holds. Only the original (id, turnNumber) with
    // isDuringSearch = false finishes the request, whatever came before it.
    void OnPackage(const RequestPtr& request, KataGoPackage package, const Clock::time_point received) {
        if (package.is_during_search) {
            Stat([](KataGoClientStats& stats) { ++stats.interim_reports; });
            return;
        }
        if (package.turn_number != request->expected_turn) {
            Stat([](KataGoClientStats& stats) { ++stats.stale_lines_dropped; });
            return;
        }
        if (request->voided) {
            // The final package of a query whose rules the engine replaced: drained, then discarded.
            if (!package.result.no_results) {
                Stat([](KataGoClientStats& stats) { ++stats.drained_packages_discarded; });
            }
            Retire(*request);
            Dispatch();
            return;
        }
        if (request->t_terminate_written.has_value()) {
            // Stop confirmation latency: from the terminate in stdin to the final package arriving, which is
            // the moment its whole line was read. Parsing it is this host's own time, which depends on the
            // build and is not the engine's confirmation.
            request->t_final_arrived = received;
            Sample(confirm_samples_, received - *request->t_terminate_written);
        }
        KataGoResult result = std::move(package.result);
        result.was_cancelled = request->t_stop.has_value();
        // The request's own two latencies: the same differences of the same three readings, or nothing.
        result.cancel_timing = engine_detail::CancelTimingOf(
            engine_detail::StopMoments{request->t_stop, request->t_terminate_written, request->t_final_arrived});
        Complete(request, std::move(result));
        Dispatch();
    }

    void OnRulesWarning(const EngineError& error) {
        const auto found = error.query_id.has_value() ? table_.find(*error.query_id) : table_.cend();
        if (found == table_.cend()) {
            Stat([](KataGoClientStats& stats) { ++stats.stale_lines_dropped; });
            return;
        }
        const RequestPtr& request = found->second;
        Stat([](KataGoClientStats& stats) { ++stats.rules_warnings; });
        // The query is void from here on; its slot stays occupied until the final package is drained.
        request->voided = true;
        request->state = RequestState::kDraining;
        ArmDeadline(request, options_.cancel_drain_timeout);
        Settle(request, error);
    }

    // An engine error that names a request ends that request and nothing else.
    void OnPerIdError(const EngineError& error) {
        const auto found = error.query_id.has_value() ? table_.find(*error.query_id) : table_.cend();
        if (found == table_.cend()) {
            Stat([](KataGoClientStats& stats) { ++stats.stale_lines_dropped; });
            return;
        }
        Stat([](KataGoClientStats& stats) { ++stats.engine_errors_with_id; });
        Complete(found->second, error);
        Dispatch();
    }

    // ---- the request's life --------------------------------------------------------------------------------------

    void SubmitOnStrand(const RequestPtr& request, const std::stop_token stop) {
        if (closing_ || broken_) {
            Complete(request, MakeError(EngineErrorCode::kProtocolError,
                                        closing_ ? "the engine client is closed" : "the engine cannot start"));
            return;
        }
        request->state = RequestState::kQueued;
        if (queue_.size() >= options_.max_queue) {
            Stat([size = queue_.size()](KataGoClientStats& stats) {
                ++stats.backpressure_rejections;
                stats.queue_peak = std::max(stats.queue_peak, size);
            });
            Complete(request, MakeError(EngineErrorCode::kQueueBackpressureTimeout,
                                        "the engine queue is full: " + std::to_string(queue_.size())
                                            + " queries are already waiting"));
            return;
        }
        submitted_.emplace(request->sequence, request);
        request->t_enqueued = Clock::now();
        request->waited_in_queue = false;
        request->queue_ms.reset();
        queue_.push_back(request);
        Stat([size = queue_.size()](KataGoClientStats& stats) { stats.queue_peak = std::max(stats.queue_peak, size); });
        RefreshLoads();
        ArmDeadline(request, options_.queue_timeout);
        request->stop_callback.emplace(stop, StopSink{this, request->sequence});
        Dispatch();
        if (request->state == RequestState::kQueued && !request->settled) {
            request->waited_in_queue = true;
        }
    }

    // Hands a request to one process. The wire id is minted here, so it carries the process generation and
    // a line of an earlier generation can never be mistaken for this request.
    bool SendTo(const RequestPtr& request, const std::size_t index) {
        Slot& slot = *slots_[index];
        request->slot = index;
        request->generation = slot.generation;
        request->expected_turn = static_cast<std::int64_t>(request->query.moves.size());  // what its packages state
        request->query.query_id = WireId('a', slot.generation, request->sequence, request->caller_id);
        const auto line = SerializeKataGoQuery(request->query);
        if (!line.has_value()) {
            Stat([](KataGoClientStats& stats) { ++stats.requests_refused; });
            Complete(request, MakeError(EngineErrorCode::kProtocolError,
                                        "the engine would reject the query: " + line.error().message));
            return false;
        }
        if (request->t_enqueued.has_value() && !request->queue_ms.has_value()) {
            request->queue_ms = request->waited_in_queue
                                    ? ElapsedQueueMs(*request->t_enqueued, Clock::now())
                                    : 0U;
        }
        request->state = RequestState::kRunning;
        request->occupies_slot = true;
        ++slot.active;
        ++in_flight_;
        Stat([count = in_flight_](KataGoClientStats& stats) { stats.in_flight_peak = std::max(stats.in_flight_peak, count); });
        RefreshLoads();
        CancelDeadline(*request);
        table_.emplace(request->query.query_id, request);
        slot.write_queue.push_back(Outbound{OutboundKind::kRequest, *line + "\n", request, {}});
        slot.write_signal.Wake();
        return true;
    }

    void Dispatch() {
        if (dispatching_) {
            dispatch_again_ = true;  // finish the current pass first; settling may call back into here
            return;
        }
        dispatching_ = true;
        do {
            dispatch_again_ = false;
            DispatchOnce();
        } while (dispatch_again_);
        dispatching_ = false;
    }

    // Moves queued requests to the process with the fewest active analyses, within the in-flight limit.
    void DispatchOnce() {
        while (!queue_.empty() && !closing_ && !broken_ && in_flight_ < options_.max_in_flight) {
            std::size_t best = kNoSlot;
            for (std::size_t step = 0; step < slots_.size(); ++step) {
                const std::size_t index = (next_slot_ + step) % slots_.size();
                const Slot& slot = *slots_[index];
                if (slot.ready && slot.channel && slot.active < options_.analysis_slots_per_process
                    && (best == kNoSlot || slot.active < slots_[best]->active)) {
                    best = index;
                }
            }
            if (best == kNoSlot) {
                break;
            }
            const RequestPtr request = queue_.front();
            queue_.pop_front();
            next_slot_ = (best + 1) % slots_.size();
            SendTo(request, best);
        }
        if (in_flight_ == 0 && queue_.empty()) {
            ArmIdle();
        } else {
            CancelTimer(*idle_timer_);
        }
    }

    void ArmIdle() {
        if (options_.idle_clear_cache_interval <= std::chrono::milliseconds(0) || closing_) {
            return;
        }
        CancelTimer(*idle_timer_);
        idle_timer_->expires_after(options_.idle_clear_cache_interval);
        idle_timer_->async_wait([self = shared_from_this()](const boost::system::error_code& ec) {
            if (!ec) {
                self->OnIdle();
            }
        });
    }

    // clear_cache goes out when nothing is in flight, so no search loses its cache.
    void OnIdle() {
        if (closing_ || in_flight_ != 0 || !queue_.empty()) {
            return;
        }
        for (std::size_t index = 0; index < slots_.size(); ++index) {
            Slot& slot = *slots_[index];
            if (!slot.ready || !slot.channel) {
                continue;
            }
            const std::string control_id = WireId('c', slot.generation, NextSequence(), "clear-cache");
            slot.write_queue.push_back(Outbound{
                OutboundKind::kClearCache, nlohmann::json{{"id", control_id}, {"action", "clear_cache"}}.dump() + "\n",
                nullptr, control_id});
            slot.write_signal.Wake();
        }
        ArmIdle();
    }

    void OnWritten(const std::size_t index, const std::uint64_t generation, const Outbound& item) {
        if (item.kind != OutboundKind::kTerminate || slots_[index]->generation != generation || item.request->settled) {
            return;
        }
        const RequestPtr& request = item.request;
        if (!request->t_stop.has_value()) {
            return;
        }
        // Cancel dispatch latency: from request_stop() to the terminate being in the engine's stdin. One
        // reading of the clock is that moment for the timestamp, the aggregate sample and the request's own
        // value alike; a second reading would add whatever lay between the two, the statistics lock included.
        const Clock::time_point written = Clock::now();
        request->t_terminate_written = written;
        Sample(dispatch_samples_, written - *request->t_stop);
    }

    void OnStop(const std::uint64_t sequence, const Clock::time_point requested) {
        const RequestPtr request = Pending(sequence);
        if (!request || request->settled || request->t_stop.has_value()) {
            return;
        }
        request->t_stop = requested;
        if (request->state == RequestState::kQueued) {
            if (request->t_enqueued.has_value() && !request->queue_ms.has_value()) {
                request->queue_ms = ElapsedQueueMs(*request->t_enqueued, requested);
            }
            std::erase(queue_, request);  // never sent, so nothing to drain
            Complete(request, CancelledBeforeDispatch());
            Dispatch();
        } else if (request->state == RequestState::kRunning) {
            request->state = RequestState::kCancelling;
            SendTerminate(request);
            ArmDeadline(request, options_.cancel_drain_timeout);
        }
        // kCancelling and kDraining are already on their way out; the final package finishes them.
    }

    // The caller's coroutine is gone. Nobody will read the outcome, but the engine must still be told to stop.
    void OnAbandon(const std::uint64_t sequence) {
        const RequestPtr request = Pending(sequence);
        if (!request || request->settled) {
            return;
        }
        Stat([](KataGoClientStats& stats) { ++stats.requests_abandoned; });
        request->wake.reset();
        OnStop(sequence, Clock::now());
    }

    void SendTerminate(const RequestPtr& request) {
        Slot& slot = *slots_[request->slot];
        const std::string control_id = WireId('c', slot.generation, NextSequence(), request->query.query_id);
        pending_control_.emplace(control_id, request->query.query_id);
        slot.write_queue.push_back(Outbound{
            OutboundKind::kTerminate,
            nlohmann::json{{"id", control_id}, {"action", "terminate"}, {"terminateId", request->query.query_id}}.dump()
                + "\n",
            request, control_id});
        slot.write_signal.Wake();
    }

    void ArmDeadline(const RequestPtr& request, const std::chrono::milliseconds delay) {
        if (!request->deadline.has_value()) {
            request->deadline.emplace(*strand_);
        }
        CancelDeadline(*request);
        request->deadline->expires_after(delay);
        request->deadline->async_wait([self = shared_from_this(), weak = std::weak_ptr<Request>(request)](
                                          const boost::system::error_code& ec) {
            if (ec) {
                return;
            }
            if (const RequestPtr request = weak.lock()) {
                self->OnDeadline(request);
            }
        });
    }

    void CancelDeadline(Request& request) {
        if (request.deadline.has_value()) {
            CancelTimer(*request.deadline);
        }
    }

    void OnDeadline(const RequestPtr& request) {
        if (request->settled) {
            if (request->voided) {
                // The engine never finished the query whose rules it replaced: it is stuck with it.
                Fault(request->slot, request->generation, EngineErrorCode::kProcessCrashed,
                      "the engine did not finish the query whose rules it replaced");
            }
            return;
        }
        if (request->state == RequestState::kQueued) {
            if (request->t_enqueued.has_value() && !request->queue_ms.has_value()) {
                request->queue_ms = ElapsedQueueMs(*request->t_enqueued, Clock::now());
            }
            Stat([](KataGoClientStats& stats) { ++stats.queue_timeouts; });
            std::erase(queue_, request);
            Complete(request, MakeError(EngineErrorCode::kQueueBackpressureTimeout,
                                        "waited " + std::to_string(options_.queue_timeout.count())
                                            + " ms for a free engine slot"));
            Dispatch();
            return;
        }
        if (request->state == RequestState::kCancelling || request->state == RequestState::kDraining) {
            // terminate was not confirmed in time: the engine counts as wedged and is restarted.
            Stat([](KataGoClientStats& stats) {
                ++stats.cancel_timeouts;
                ++stats.stop_samples_excluded;
            });
            Fault(request->slot, request->generation, EngineErrorCode::kProcessCrashed,
                  "the engine restarted after a cancel timed out", request.get());
        }
    }

    // ---- settling -----------------------------------------------------------------------------------------------

    RequestPtr Pending(const std::uint64_t sequence) {
        const auto found = submitted_.find(sequence);
        return found == submitted_.end() ? nullptr : found->second;
    }

    static std::string Describe(const Request& request) {
        if (!request.outcome.has_value() || request.outcome->has_value()) {
            return std::string("no error is available");
        }
        return request.outcome->error().message;
    }

    // Delivers the outcome, once. A request may stay behind for draining; Retire removes it.
    bool Settle(const RequestPtr& request, Expected<KataGoResult, EngineError> outcome) {
        if (request->settled) {
            return false;
        }
        request->settled = true;
        if (!outcome.has_value()) {
            outcome.error().query_id = request->caller_id;  // the caller knows its own ids, not the ones on the wire
            if (request->queue_ms.has_value() && !outcome.error().queue_ms.has_value()) {
                outcome.error().queue_ms = request->queue_ms;
            }
        } else if (request->queue_ms.has_value() && !outcome->queue_ms.has_value()) {
            outcome->queue_ms = request->queue_ms;
        }
        request->stop_callback.reset();
        // The outcome is stored and published first. The caller reads it once its wait has ended, and a post
        // only makes visible what was written before it.
        request->outcome = std::move(outcome);
        request->delivered.store(true, std::memory_order_release);
        if (const std::shared_ptr<CallerWake> wake = request->wake.lock()) {
            net::post(wake->strand, [wake] {
                if (wake->timer) {
                    CancelTimer(*wake->timer);
                }
            });
        }
        if (request->done) {
            request->done->Wake();
        }
        // A warm-up is part of the engine's start-up, not a request: it has its own counter.
        if (request->warmup) {
            return true;
        }
        const bool cancelled = request->t_stop.has_value();
        Stat([&](KataGoClientStats& stats) {
            if (request->outcome->has_value()) {
                ++stats.requests_completed;
                stats.requests_cancelled += cancelled ? 1 : 0;
                consecutive_faults_ = 0;
            } else {
                ++stats.requests_failed;
            }
        });
        return true;
    }

    void Retire(Request& request) {
        if (request.retired) {
            return;
        }
        request.retired = true;
        request.state = RequestState::kClosed;
        CancelDeadline(request);
        submitted_.erase(request.sequence);
        if (request.occupies_slot) {
            slots_[request.slot]->active--;
            --in_flight_;
            request.occupies_slot = false;
        }
        table_.erase(request.query.query_id);
        // A terminate whose request is gone needs no echo any more.
        for (auto it = pending_control_.begin(); it != pending_control_.end();) {
            it = table_.find(it->second) == table_.end() ? pending_control_.erase(it) : std::next(it);
        }
        RefreshLoads();
    }

    void Complete(const RequestPtr& request, Expected<KataGoResult, EngineError> outcome) {
        if (Settle(request, std::move(outcome))) {
            Retire(*request);
        }
    }

    void Complete(const RequestPtr& request, const EngineError& error) {
        Complete(request, tl::unexpected(error));
    }

    void Settle(const RequestPtr& request, const EngineError& error) {
        Settle(request, tl::unexpected(error));
    }

    // ---- faults --------------------------------------------------------------------------------------------------

    std::string StderrTail(const Slot& slot) const {
        std::string text;
        for (const std::string& line : slot.stderr_tail) {
            text += "\n    ";
            text += line;
        }
        return text;
    }

    // Ends the process of the slot: with `ask_first` it is told to exit and killed `grace` later if it is
    // still there, otherwise only the kill after `grace` is armed. The weak reference never reaches the
    // process of a later generation.
    void StopProcess(const std::size_t index, const std::chrono::milliseconds grace, const bool ask_first) {
        Slot& slot = *slots_[index];
        if (!slot.channel || slot.exited) {
            return;
        }
        if (ask_first && slot.channel->process) {
            boost::system::error_code ec;
            slot.channel->process->terminate(ec);
        }
        const std::weak_ptr<Channel> weak = slot.channel;
        CancelTimer(slot.kill_timer);
        slot.kill_timer.expires_after(grace);
        slot.kill_timer.async_wait([weak](const boost::system::error_code& ec) {
            if (ec) {
                return;
            }
            if (const std::shared_ptr<Channel> channel = weak.lock(); channel && channel->process) {
                boost::system::error_code kill_error;
                channel->process->terminate(kill_error);
            }
        });
    }

    // One generation of one process is unusable: every request it holds fails, the process is stopped and,
    // unless the client is closing, started again after a backoff. `victim` is the request whose cancel
    // timed out; the others are told why they were lost.
    void Fault(const std::size_t index, const std::uint64_t generation, const EngineErrorCode code,
               const std::string& message, const Request* victim = nullptr) {
        Slot& slot = *slots_[index];
        if (slot.generation != generation || slot.faulted) {
            return;
        }
        CancelTimer(slot.exit_timer);
        slot.faulted = true;
        slot.ready = false;
        ++consecutive_faults_;
        Stat([](KataGoClientStats& stats) { ++stats.generation_faults; });
        const std::string detail = message + StderrTail(slot);
        // A fault seen before the start-up was decided is a failed start.
        Verdict(MakeError(code, detail));
        std::vector<RequestPtr> held;
        for (const auto& [id, request] : table_) {
            if (request->slot == index && request->generation == generation) {
                held.push_back(request);
            }
        }
        for (const RequestPtr& request : held) {
            if (request->settled) {
                Retire(*request);  // a voided query that was being drained
                continue;
            }
            if (request->t_stop.has_value() && !request->t_terminate_written.has_value()) {
                // Its stop never reached the engine: that says nothing about how fast the engine stops.
                Stat([](KataGoClientStats& stats) { ++stats.stop_samples_excluded; });
            }
            if (request.get() == victim) {
                Complete(request, MakeError(EngineErrorCode::kCancelTimeout,
                                            "the engine did not confirm terminate within "
                                                + std::to_string(options_.cancel_drain_timeout.count()) + " ms"));
            } else {
                Complete(request, MakeError(code, detail));
            }
        }
        StopProcess(index, kKillDelay, true);
        UpdatePids();
        if (closing_) {
            MaybeClosed();
            return;
        }
        LaunchSlot(index, Backoff(consecutive_faults_));
        Dispatch();
    }

    void OnExit(const std::size_t index, const std::uint64_t generation, const int code) {
        Slot& slot = *slots_[index];
        slot.state_signal.Wake();
        if (slot.generation != generation) {
            return;  // the exit of a generation that was already replaced
        }
        slot.exited = true;
        slot.exit_code = code;
        CancelTimer(slot.kill_timer);
        CancelTimer(slot.exit_timer);
        slot.ready = false;
        UpdatePids();
        if (slot.faulted || closing_) {
            MaybeClosed();
            return;
        }
        // An engine that leaves on its own is a crash, whatever its exit code says.
        Fault(index, generation, EngineErrorCode::kProcessCrashed,
              "the engine exited with code " + std::to_string(code));
    }

    // ---- closing -------------------------------------------------------------------------------------------------

    void BeginClose() {
        if (closing_) {
            return;
        }
        closing_ = true;
        CancelTimer(*idle_timer_);
        const EngineError error = MakeError(EngineErrorCode::kProtocolError, "the engine client is closed");
        const Clock::time_point close_now = Clock::now();
        while (!queue_.empty()) {
            const RequestPtr request = queue_.front();
            queue_.pop_front();
            if (request->t_enqueued.has_value() && !request->queue_ms.has_value()) {
                request->queue_ms = ElapsedQueueMs(*request->t_enqueued, close_now);
            }
            Complete(request, error);
        }
        std::vector<RequestPtr> held;
        for (const auto& [id, request] : table_) {
            held.push_back(request);
        }
        for (const RequestPtr& request : held) {
            if (!request->settled) {
                Settle(request, error);
            }
            Retire(*request);
        }
        for (std::size_t index = 0; index < slots_.size(); ++index) {
            Slot& slot = *slots_[index];
            slot.ready = false;
            if (!slot.channel || slot.exited) {
                continue;
            }
            // Like at the engine's own console: the end of stdin tells it to quit.
            if (!slot.channel->stdin_closed) {
                boost::system::error_code close_error;
                slot.channel->stdin_.close(close_error);
                slot.channel->stdin_closed = true;
            }
            StopProcess(index, options_.shutdown_grace, false);
        }
        UpdatePids();
        MaybeClosed();
    }

    // Once no process is left, the engine thread has nothing more to do.
    void MaybeClosed() {
        if (!closing_) {
            return;
        }
        for (const auto& slot : slots_) {
            if (slot->channel && !slot->exited) {
                return;
            }
        }
        io_->stop();
    }

    // The engine thread is gone: nothing can run on the strand again, so settle everything in place.
    void AbortAll(const std::string& message) {
        if (closing_) {
            return;
        }
        const EngineError error = MakeError(EngineErrorCode::kProcessCrashed, message);
        Verdict(error);
        const Clock::time_point close_now = Clock::now();
        while (!queue_.empty()) {
            const RequestPtr request = queue_.front();
            queue_.pop_front();
            if (request->t_enqueued.has_value() && !request->queue_ms.has_value()) {
                request->queue_ms = ElapsedQueueMs(*request->t_enqueued, close_now);
            }
            Complete(request, error);
        }
        std::vector<RequestPtr> held;
        for (const auto& [id, request] : table_) {
            held.push_back(request);
        }
        for (const RequestPtr& request : held) {
            if (!request->settled) {
                Settle(request, error);
            }
            Retire(*request);
        }
        closing_ = true;
        for (std::size_t index = 0; index < slots_.size(); ++index) {
            slots_[index]->ready = false;
            StopProcess(index, kKillDelay, true);
        }
    }

    // ---- bookkeeping --------------------------------------------------------------------------------------------

    // nullopt counts a process that became ready; an error ends the start-up with that error.
    void Verdict(const std::optional<EngineError>& failure) {
        std::lock_guard<std::mutex> lock(start_mutex_);
        if (start_decided_) {
            return;
        }
        if (failure.has_value()) {
            start_decided_ = true;
            start_error_ = failure;
        } else if (std::all_of(slots_.begin(), slots_.end(), [](const auto& slot) { return slot->ready; })) {
            start_decided_ = true;
        }
        start_cv_.notify_all();
    }

    void UpdatePids() {
        std::vector<std::uint64_t> pids;
        std::size_t ready = 0;
        for (const auto& slot : slots_) {
            if (slot->channel && !slot->exited && slot->channel->process) {
                pids.push_back(static_cast<std::uint64_t>(slot->channel->process->id()));
            }
            ready += slot->ready ? 1 : 0;
        }
        std::lock_guard<std::mutex> lock(data_mutex_);
        pids_ = std::move(pids);
        stats_.process_count = ready;
    }

    // ---- state ---------------------------------------------------------------------------------------------------

    KataGoClientOptions options_;
    std::unique_ptr<net::io_context> io_;
    std::optional<Strand> strand_;  // released in Cleanup, before the io_context goes away
    net::executor_work_guard<Executor> work_;
    std::unique_ptr<net::steady_timer> idle_timer_;

    std::mutex gate_;  // closed_, and the order of what is posted to the strand against closing
    bool closed_ = false;
    bool finished_ = false;  // the engine thread has left run(): nothing can be posted any more

    mutable std::mutex data_mutex_;  // statistics and process ids
    KataGoClientStats stats_;
    std::vector<double> dispatch_samples_;
    std::vector<double> confirm_samples_;
    std::vector<double> handover_samples_;        // final package arrived -> the caller's coroutine resumed
    std::vector<double> stop_to_caller_samples_;  // terminate written -> the caller's coroutine resumed
    std::vector<std::uint64_t> pids_;

    std::mutex start_mutex_;  // the start-up verdict for the constructing thread
    std::condition_variable start_cv_;
    bool start_decided_ = false;
    std::optional<EngineError> start_error_;

    // Below: the engine strand only.
    std::atomic<std::uint64_t> sequence_{0};
    std::uint64_t generation_counter_ = 0;
    std::uint64_t consecutive_faults_ = 0;
    std::size_t next_slot_ = 0;
    bool closing_ = false;
    bool broken_ = false;
    bool dispatching_ = false;
    bool dispatch_again_ = false;

    std::vector<std::unique_ptr<Slot>> slots_;
    std::map<std::uint64_t, RequestPtr> submitted_;                    // by sequence, until retired
    std::map<std::string, RequestPtr, std::less<>> table_;             // dispatched, by wire id
    std::deque<RequestPtr> queue_;                                     // waiting for a slot, FIFO
    std::map<std::string, std::string, std::less<>> pending_control_;  // control id -> analysis wire id
    std::size_t in_flight_ = 0;

    simdjson::ondemand::parser parser_;
    std::string scratch_;
#ifdef _WIN32
    std::optional<WinJobGuard> job_;
#endif
};

KataGoClient::KataGoClient(std::shared_ptr<Core> core) : core_(std::move(core)) {}

KataGoClient::~KataGoClient() {
    if (!core_) {
        return;
    }
    core_->PostClose();
    if (thread_.joinable()) {
        thread_.join();
    }
    core_->Cleanup();
}

Expected<std::unique_ptr<KataGoClient>, EngineError> KataGoClient::Create(KataGoClientOptions options) {
    const auto refused = [](std::string message) {
        return tl::unexpected(MakeError(EngineErrorCode::kProtocolError, std::move(message)));
    };
    if (options.executable.empty()) {
        return refused("KataGoClientOptions.executable must name the engine");
    }
    if (options.process_count == 0 || options.max_in_flight == 0 || options.analysis_slots_per_process == 0) {
        return refused("KataGoClientOptions: process_count, max_in_flight and analysis_slots_per_process must be at least 1");
    }
    if (options.queue_timeout <= std::chrono::milliseconds(0) || options.cancel_drain_timeout <= std::chrono::milliseconds(0)
        || options.startup_timeout <= std::chrono::milliseconds(0) || options.shutdown_grace <= std::chrono::milliseconds(0)) {
        return refused("KataGoClientOptions: the timeouts must be positive");
    }
    auto core = std::make_shared<Core>(std::move(options));
    std::unique_ptr<KataGoClient> client(new KataGoClient(std::move(core)));
    client->thread_ = std::jthread([core = client->core_] {
        core->Run();
    });
    if (const Expected<void, EngineError> started = client->core_->WaitInitialStart(); !started.has_value()) {
        return tl::unexpected(started.error());  // the client being destroyed closes whatever was started
    }
    return client;
}

boost::asio::awaitable<Expected<KataGoResult, EngineError>> KataGoClient::async_analyze(const KataGoQuery& query,
                                                                                        std::stop_token stop) {
    std::shared_ptr<Core> core = core_;
    auto request = std::make_shared<Core::Request>();
    request->caller_id = query.query_id;
    request->query = query;
    request->sequence = core->NextSequence();
    // The wait runs on a strand of the caller's executor: the timer is only ever touched inside it, by the
    // coroutine itself or by the engine strand's post, whatever number of threads run the caller.
    std::shared_ptr<CallerWake> wake = std::make_shared<CallerWake>(net::make_strand(co_await net::this_coro::executor));
    request->wake = wake;
    try {
        co_await net::post(wake->strand, net::use_awaitable);
        wake->timer = std::make_shared<net::steady_timer>(wake->strand);
        wake->timer->expires_at(Clock::time_point::max());
        // Submitted from inside the strand, and the wait on the timer starts right after this coroutine
        // suspends: the engine cannot complete the request before the wait is under way.
        const bool submitted = core->Submit(request, stop);
        if (submitted) {
            co_await wake->timer->async_wait(net::as_tuple(net::use_awaitable));
        } else {
            co_return tl::unexpected(MakeError(EngineErrorCode::kProtocolError, "the engine client is closed",
                                               request->caller_id));
        }
    } catch (const boost::system::system_error& e) {
        if (e.code() != net::error::operation_aborted) {
            throw;
        }
        // The caller's coroutine was cancelled: asio stops the wait with operation_aborted.
    }
    if (request->delivered.load(std::memory_order_acquire)) {
        core->RecordHandover(request);
        co_return std::move(*request->outcome);
    }
    // The caller stopped waiting before the engine answered.
    core->DeliverAbandon(request->sequence);
    co_return tl::unexpected(
        MakeError(EngineErrorCode::kProtocolError, "the caller stopped waiting for the query", request->caller_id));
}

KataGoClientStats KataGoClient::Stats() const {
    return core_->Stats();
}

std::vector<std::uint64_t> KataGoClient::ProcessIds() const {
    return core_->ProcessIds();
}

Expected<KataGoClientOptions, EngineError> KataGoClientOptionsFromManifest(const EngineManifest& manifest) {
    const EngineAnalysisConfig& config = manifest.analysis_config;
    KataGoClientOptions options;
    options.executable = manifest.executable_path;
    options.arguments = {"analysis", "-config", PathText(manifest.analysis_config_path), "-model",
                         PathText(manifest.model_path)};
    options.working_directory = manifest.executable_path.parent_path();
    options.expected_version = manifest.engine_version;
    options.required_config_lines = {
        "reportAnalysisWinratesAs = " + config.report_analysis_winrates_as,
        "ignorePreRootHistory = " + std::string(config.ignore_pre_root_history ? "true" : "false"),
        "ignoreAllHistory = " + std::string(config.ignore_all_history ? "true" : "false"),
    };
    options.process_count = config.engine_process_count;
    options.max_in_flight = config.max_in_flight;
    options.max_queue = config.max_queue;
    options.analysis_slots_per_process = config.max_analysis_threads;
    if (config.engine_process_count == 0 || config.max_in_flight == 0 || config.max_analysis_threads == 0) {
        return tl::unexpected(MakeError(EngineErrorCode::kProtocolError,
                                        "the manifest's analysis_config needs engine_process_count, max_in_flight and"
                                        " max_analysis_threads of at least 1"));
    }
    if (config.ignore_pre_root_history || config.ignore_all_history) {
        return tl::unexpected(MakeError(EngineErrorCode::kProtocolError,
                                        "the manifest's analysis_config must keep the full history"
                                        " (ignorePreRootHistory = false, ignoreAllHistory = false)"));
    }
    if (manifest.backend == EngineBackend::kTensorRT) {
        // The TensorRT backend builds its engine cache while it starts. One small search on every fresh
        // process, before the first real query, also covers whatever it leaves to the first evaluation.
        KataGoQuery warmup;
        warmup.query_id = "warm-up";
        warmup.calibrated_komi = 7.5f;
        warmup.max_visits = 8;
        options.warmup_query = warmup;
    }
    return options;
}

Expected<std::unique_ptr<KataGoClient>, EngineError> OpenKataGoClient(const std::filesystem::path& manifest_path,
                                                                      const ManifestLoadOptions& load_options) {
    ManifestLoadOptions startup_options = load_options;
    if (startup_options.verification == ManifestVerification::kIdentity) {
        startup_options.verification = ManifestVerification::kCore;
    }
    const Expected<EngineManifest, EngineError> manifest = LoadEngineManifest(manifest_path, startup_options);
    if (!manifest.has_value()) {
        return tl::unexpected(manifest.error());
    }
    const Expected<KataGoClientOptions, EngineError> options = KataGoClientOptionsFromManifest(*manifest);
    if (!options.has_value()) {
        return tl::unexpected(options.error());
    }
    return KataGoClient::Create(std::move(*options));
}

} // namespace tsumego::v1
