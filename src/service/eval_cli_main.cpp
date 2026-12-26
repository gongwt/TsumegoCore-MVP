// T5.1: tsumego-eval, the JSONL batch-evaluation CLI.
//
//     tsumego-eval --manifest <engine_manifest.<os>.json> [--out-traces <traces.jsonl>] < problems.jsonl
//
// One line of UTF-8 JSON goes in for each problem, ended by LF or CRLF, and one line of UTF-8 + LF JSON
// comes out for each on stdout, with the same problem_id: the summary of the design document's "CLI、配置与
// 轨迹交换格式". The problems are solved one after another by the real KataGoFramedSolver on the engine the
// manifest starts; a record that is settled by rule needs no query. Each trajectory goes to --out-traces,
// one line per problem, written through the bundled export of the solver.
//
// Exit codes. 0: the batch was completed, a line for every problem. 1: an engine or I/O fault: the engine
// could not be started, a solve did not return, a line could not be written, or a problem ended with
// stop_reason kEngineError (the batch goes on to the end, so that one engine fault does not cost the
// other problems; stderr names each problem it happened to). 2: an invocation or configuration error: an
// argument (a --manifest or --out-traces given an empty path included), the manifest, or a line that
// cannot stand for one problem (its line number goes to stderr and the batch ends there).
//
// The order of the checks: the arguments; the manifest as a document (its structure, lock items and self
// hash); the traces file (it must not be one of the files the batch uses: read, or written its summaries
// to); then the lines as they come. The engine files are hashed and the engine is started when the first
// readable problem arrives, so that a batch that begins with an unreadable line costs neither the hashing
// nor the start-up; an empty batch still verifies and starts the engine before it is called complete. The
// manifest is read once more for that, and has to be the document it was at first: a batch is bound to one
// manifest (its frozen budget and the identity every trace carries come from it), so one that was replaced
// under the batch is a configuration error, reported before anything is solved.

#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include <CLI/CLI.hpp>

#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#include <windows.h>
#else
#include <csignal>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include "service/solver_service.hpp"
#include "solver/tree_distiller.hpp"

namespace {

namespace fs = std::filesystem;
using namespace tsumego::v1;

constexpr int kComplete = 0;
constexpr int kEngineOrIoFault = 1;
constexpr int kUsageOrConfiguration = 2;

// A problem record holds at most 20,000 characters of SGF and 400 moves; a line longer than this is not one.
constexpr std::size_t kMaxLineBytes = 1024U * 1024U;

void Say(const std::string& text) {
    std::cerr << "tsumego-eval: " << text << '\n';
    std::cerr.flush();
}

int Refuse(const std::string& text) {
    Say(text);
    return kUsageOrConfiguration;
}

int Fail(const std::string& text) {
    Say(text);
    return kEngineOrIoFault;
}

// The bytes of stdin and stdout go through as they are: no CRLF translation, no end-of-file character.
void BinaryStdio() {
#ifdef _WIN32
    _setmode(_fileno(stdin), _O_BINARY);
    _setmode(_fileno(stdout), _O_BINARY);
#else
    // A reader that has gone (a closed pipe) is a failed write to report, not the end of the process.
    std::signal(SIGPIPE, SIG_IGN);
#endif
}

// What the last failed call of the C runtime reports, in English whatever the system's language is.
std::string ErrorText() {
    return std::generic_category().message(errno);
}

// A path as UTF-8 text, and a path from UTF-8 text: the command line is UTF-8 on every platform (CLI11
// reads it from the wide command line on Windows).
std::string PathText(const fs::path& path) {
    const std::u8string text = path.u8string();
    return std::string(reinterpret_cast<const char*>(text.data()), text.size());
}

fs::path Utf8Path(const std::string& text) {
    return fs::path(std::u8string_view(reinterpret_cast<const char8_t*>(text.data()), text.size()));
}

// ---- files, and which are one file ---------------------------------------------------------------------------

// What makes a file itself: on Windows its volume and its index, elsewhere its device and its inode. Two
// paths to one file, a hard link and a symbolic link to it all have the identity of that file. Not held
// when there is no regular file to speak of: nothing there, a pipe, a terminal, a directory.
struct FileIdentity {
    bool held = false;
    std::uint64_t first = 0U;
    std::uint64_t second = 0U;
};

bool operator==(const FileIdentity& one, const FileIdentity& other) {
    return one.held && other.held && one.first == other.first && one.second == other.second;
}

#ifdef _WIN32

FileIdentity IdentityOf(const HANDLE handle) {
    BY_HANDLE_FILE_INFORMATION information{};
    FileIdentity identity;
    if (::GetFileType(handle) == FILE_TYPE_DISK && ::GetFileInformationByHandle(handle, &information) &&
        (information.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0U) {
        identity.held = true;
        identity.first = (static_cast<std::uint64_t>(information.nFileIndexHigh) << 32U) | information.nFileIndexLow;
        identity.second = information.dwVolumeSerialNumber;
    }
    return identity;
}

// The file at `path`, when there is one. Opened for its attributes only and shared with everyone, so that
// nothing is locked and nothing is changed; a symbolic link is followed to its file.
std::optional<FileIdentity> IdentityOf(const fs::path& path) {
    const HANDLE handle = ::CreateFileW(path.c_str(), 0U, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                        nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
        return std::nullopt;
    }
    const FileIdentity identity = IdentityOf(handle);
    ::CloseHandle(handle);
    return identity;
}

FileIdentity IdentityOfStdin() {
    return IdentityOf(::GetStdHandle(STD_INPUT_HANDLE));
}

FileIdentity IdentityOfStdout() {
    return IdentityOf(::GetStdHandle(STD_OUTPUT_HANDLE));
}

#else

FileIdentity IdentityOf(const int descriptor) {
    struct stat status {};
    FileIdentity identity;
    if (::fstat(descriptor, &status) == 0 && S_ISREG(status.st_mode)) {
        identity.held = true;
        identity.first = static_cast<std::uint64_t>(status.st_dev);
        identity.second = static_cast<std::uint64_t>(status.st_ino);
    }
    return identity;
}

// The file at `path`, when there is one; a symbolic link is followed to its file.
std::optional<FileIdentity> IdentityOf(const fs::path& path) {
    struct stat status {};
    if (::stat(path.c_str(), &status) != 0) {
        return std::nullopt;
    }
    FileIdentity identity;
    if (S_ISREG(status.st_mode)) {
        identity.held = true;
        identity.first = static_cast<std::uint64_t>(status.st_dev);
        identity.second = static_cast<std::uint64_t>(status.st_ino);
    }
    return identity;
}

FileIdentity IdentityOfStdin() {
    return IdentityOf(STDIN_FILENO);
}

FileIdentity IdentityOfStdout() {
    return IdentityOf(STDOUT_FILENO);
}

#endif

// A file the batch uses in its own right: what stderr is to call it, why --out-traces must not be it,
// where it is (not known for the standard streams), and which file it is.
struct NamedFile {
    std::string what;
    std::string why;
    fs::path path;
    FileIdentity identity;
};

// The files a run of this command line reads, from its input to the engine's weights, and the one it writes
// its summaries to. --out-traces must name none of them.
std::vector<NamedFile> FilesTheBatchUses(const fs::path& manifest, const EngineManifest& document) {
    constexpr std::string_view kEmptied = "it would be emptied before the batch has read it";
    const auto entry = [kEmptied](std::string what, const fs::path& path) {
        return NamedFile{std::move(what), std::string(kEmptied), path, IdentityOf(path).value_or(FileIdentity{})};
    };
    std::vector<NamedFile> files;
    files.push_back(NamedFile{"the input on stdin", std::string(kEmptied), {}, IdentityOfStdin()});
    files.push_back(NamedFile{"the output on stdout", "the summaries and the traces would be written over each other",
                              {}, IdentityOfStdout()});
    files.push_back(entry("the manifest", manifest));
    files.push_back(entry("the analysis config", document.analysis_config_path));
    files.push_back(entry("the engine", document.executable_path));
    files.push_back(entry("the model", document.model_path));
    return files;
}

// What is there of stdin: one call, back as soon as any bytes have arrived, with the rest asked for by the
// next. (fread goes on reading until its whole request is in or the input has ended: a caller that keeps
// stdin open while it reads the answers would never be answered.)
long ReadSome(char* target, const std::size_t capacity) {
#ifdef _WIN32
    return _read(_fileno(stdin), target, static_cast<unsigned int>(capacity));
#else
    return ::read(STDIN_FILENO, target, capacity);
#endif
}

// Reads stdin line by line. A line ends at LF, and a CR right before that LF belongs to the break; the last
// line may end at the end of the input without one. A CR that no LF follows is none of these: it is a byte
// of the line, so that a last line of one CR is a line (a blank one), not an empty batch, and the record
// before it has had its line break.
class LineReader {
public:
    enum class Status {
        kLine,
        kEnd,
        kTooLong,
        kReadError,
    };

    Status Next(std::string& line) {
        line.clear();
        for (;;) {
            if (begin_ == end_ && !Refill()) {
                if (failed_) {
                    return Status::kReadError;
                }
                // The end of the input: the last line, when it has no break. Its bytes are the line's as
                // they are.
                return line.empty() ? Status::kEnd : Status::kLine;
            }
            const char* const start = buffer_.data() + begin_;
            const std::size_t left = end_ - begin_;
            const void* const found = std::memchr(start, '\n', left);
            const std::size_t taken =
                found != nullptr ? static_cast<std::size_t>(static_cast<const char*>(found) - start) : left;
            line.append(start, taken);
            begin_ += taken + (found != nullptr ? 1U : 0U);
            if (line.size() > kMaxLineBytes) {
                return Status::kTooLong;
            }
            if (found != nullptr) {
                // The break was met: the CR before it, when there is one, is the break's too.
                StripBreak(line);
                return Status::kLine;
            }
        }
    }

private:
    static void StripBreak(std::string& line) {
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
    }

    // Fills the buffer; false at the end of the input or on a read error.
    bool Refill() {
        begin_ = 0U;
        const long amount = ReadSome(buffer_.data(), buffer_.size());
        failed_ = amount < 0;
        end_ = failed_ ? 0U : static_cast<std::size_t>(amount);
        return end_ != 0U;
    }

    std::string buffer_ = std::string(64U * 1024U, '\0');
    std::size_t begin_ = 0U;
    std::size_t end_ = 0U;
    bool failed_ = false;
};

// Hashes the engine files the manifest names (kCore), proves the manifest the document the batch began
// with, and starts the engine. The frozen budget of the batch came from `identity`'s document, and the
// identity every trace carries comes from this one read: they may not be two.
Expected<std::unique_ptr<TsumegoSolverService>, SolverServiceError> StartEngine(
    const fs::path& manifestPath, const std::string_view identity) {
    const Expected<EngineManifest, EngineError> manifest = LoadEngineManifest(manifestPath, ManifestLoadOptions{});
    if (!manifest) {
        return tl::unexpected(SolverServiceError{
            SolverServiceErrorCode::kConfiguration,
            "engine manifest " + PathText(manifestPath) + ": " + manifest.error().message});
    }
    if (manifest->manifest_sha256 != identity) {
        return tl::unexpected(SolverServiceError{
            SolverServiceErrorCode::kConfiguration,
            "engine manifest " + PathText(manifestPath) + " changed under the batch: read as " + std::string(identity) +
                " when the batch began and found as " + manifest->manifest_sha256 +
                " when the engine files were hashed; a batch is bound to one manifest"});
    }
    return TsumegoSolverService::Open(*manifest);
}

// 2 for a configuration the engine cannot be started from, 1 for an engine that does not start.
int EngineNotStarted(const SolverServiceError& fault) {
    return fault.code == SolverServiceErrorCode::kConfiguration ? Refuse(fault.message) : Fail(fault.message);
}

std::string LineRefusal(const std::string_view number, const ProblemImportError& fault) {
    const std::string at = "line " + std::string(number) + ": ";
    return fault.field == "line" ? at + fault.reason : at + fault.field + ": " + fault.reason;
}

int Run(const int argc, char** argv) {
    CLI::App app{"Solve the JSONL problems on stdin with KataGo, one summary line per problem on stdout."};
    bool blind = false;
    app.add_flag("--blind", blind, "require a pre_blind manifest with frozen solver settings");
    std::string manifestText;
    std::string tracesText;
    app.add_option("--manifest", manifestText, "engine_manifest.<os>.json: the engine to start (required)")
        ->required(true);
    CLI::Option* const tracesOption =
        app.add_option("--out-traces", tracesText, "write one TrajectoryRecord per problem to this file, UTF-8 + LF");
    app.footer(
        "Input: one problem record per line, UTF-8, LF or CRLF (bench/schemas/problem_jsonl.schema.json).\n"
        "Output: one summary per problem on stdout, UTF-8 + LF (bench/schemas/eval_summary.schema.json).\n"
        "Exit codes: 0 batch complete; 1 engine or I/O fault, or a problem ended with stop_reason\n"
        "kEngineError; 2 invocation or configuration error, or a line that is not one problem.");
    try {
        app.parse(argc, app.ensure_utf8(argv));
    } catch (const CLI::ParseError& error) {
        const int code = app.exit(error);
        return code == 0 ? kComplete : kUsageOrConfiguration;
    }
    // A path that is no path. Omitted, an option asks for nothing; given empty, it is an error of the
    // invocation and not a request for no traces, or a manifest nobody named. What the option was given
    // is told from the fact that it was: an empty word is not the option's absence.
    if (manifestText.empty()) {
        return Refuse("--manifest: the path is empty");
    }
    if (tracesOption->count() != 0 && tracesText.empty()) {
        return Refuse("--out-traces: the path is empty");
    }
    const fs::path manifest = Utf8Path(manifestText);

    // The manifest as a document: its structure, lock items and self hash, without the engine files. Its
    // frozen default budget is where a record's omitted budget fields come from, and its hash is the one
    // identity the batch is bound to.
    ManifestLoadOptions document;
    document.verification = ManifestVerification::kIdentity;
    document.require_pre_blind = blind;
    const Expected<EngineManifest, EngineError> read = LoadEngineManifest(manifest, document);
    if (!read) {
        return Refuse("engine manifest " + manifestText + ": " + read.error().message);
    }
    const SolverConfig frozenDefaults = read->solver_config.value_or(SolverConfig{});
    const std::string identity = read->manifest_sha256;

    // Opened before the first solve, so that a path that cannot be written fails before any work is done.
    // It is emptied as it is opened: before that, it is proven to be no file the batch uses, whichever way
    // its path spells that file.
    std::ofstream traces;
    if (!tracesText.empty()) {
        const fs::path tracesPath = Utf8Path(tracesText);
        const std::optional<FileIdentity> tracesFile = IdentityOf(tracesPath);
        if (tracesFile.has_value()) {
            for (const NamedFile& file : FilesTheBatchUses(manifest, *read)) {
                if (file.identity == *tracesFile) {
                    const std::string where = file.path.empty() ? std::string() : " (" + PathText(file.path) + ")";
                    return Refuse("--out-traces " + tracesText + " is " + file.what + where + ": " + file.why);
                }
            }
        }
        traces.open(tracesPath, std::ios::binary | std::ios::trunc);
        if (!traces.is_open()) {
            return Fail("cannot open --out-traces for writing: " + tracesText);
        }
    }

    LineReader lines;
    std::unique_ptr<TsumegoSolverService> service;
    std::set<std::string> seen;
    std::size_t problems = 0U;
    std::size_t engineErrors = 0U;
    std::string line;
    for (std::size_t number = 1U;; ++number) {
        const LineReader::Status status = lines.Next(line);
        const std::string at = "line " + std::to_string(number) + ": ";
        if (status == LineReader::Status::kReadError) {
            return Fail("cannot read stdin: " + ErrorText());
        }
        if (status == LineReader::Status::kTooLong) {
            return Refuse(at + "is longer than " + std::to_string(kMaxLineBytes) + " bytes");
        }
        if (status == LineReader::Status::kEnd) {
            break;
        }
        const Expected<ImportedProblem, ProblemImportError> imported = ImportProblemJsonLine(line, frozenDefaults);
        if (!imported) {
            return Refuse(LineRefusal(std::to_string(number), imported.error()));
        }
        if (!seen.insert(imported->problem_id).second) {
            return Refuse(at + "problem_id: " + imported->problem_id +
                          " appears a second time: a problem_id is unique in one input");
        }
        if (service == nullptr) {
            // The engine files are hashed (kCore) before anything is started, and the manifest is the
            // document the batch began with.
            Expected<std::unique_ptr<TsumegoSolverService>, SolverServiceError> started = StartEngine(manifest, identity);
            if (!started) {
                return EngineNotStarted(started.error());
            }
            service = std::move(*started);
        }

        const Expected<SolveWithExportResult, SolverServiceError> solved =
            service->Solve(imported->problem, imported->problem_id);
        if (!solved) {
            return Fail(imported->problem_id + ": " + solved.error().message);
        }
        const SolveReport& report = solved->report();

        // The trace first: a summary that was printed always has its trace on disk.
        if (traces.is_open()) {
            const Expected<std::string, ErrorDetail> record = SerializeTrajectoryRecordJson(
                imported->problem, *solved, imported->problem_id, service->config().manifest_sha256);
            if (!record) {
                return Fail(imported->problem_id + ": the trajectory could not be exported: " +
                            record.error().field + ": " + record.error().reason);
            }
            traces.write(record->data(), static_cast<std::streamsize>(record->size()));
            traces.put('\n');
            traces.flush();
            if (!traces.good()) {
                return Fail("cannot write --out-traces: " + tracesText);
            }
        }

        const std::string summary = FormatEvalSummaryJson(report, imported->problem_id);
        std::fwrite(summary.data(), 1U, summary.size(), stdout);
        std::fputc('\n', stdout);
        std::fflush(stdout);
        if (std::ferror(stdout) != 0) {
            return Fail("cannot write stdout: " + ErrorText());
        }
        ++problems;
        if (report.stop_reason == StopReason::kEngineError) {
            ++engineErrors;
            const std::string reason =
                report.error_detail.has_value() ? report.error_detail->reason : std::string("engine error");
            Say(imported->problem_id + ": the engine failed: " + reason);
        }
    }

    // An empty batch is called complete only once the configuration is proven: the engine is verified and
    // started, from the manifest the batch began with.
    if (service == nullptr) {
        Expected<std::unique_ptr<TsumegoSolverService>, SolverServiceError> started = StartEngine(manifest, identity);
        if (!started) {
            return EngineNotStarted(started.error());
        }
        service = std::move(*started);
    }
    if (engineErrors > 0U) {
        Say(std::to_string(engineErrors) + " of " + std::to_string(problems) +
            " problems ended with stop_reason kEngineError");
        return kEngineOrIoFault;
    }
    return kComplete;
}

} // namespace

int main(int argc, char** argv) {
    BinaryStdio();
    try {
        return Run(argc, argv);
    } catch (const std::exception& error) {
        Say(std::string("the batch ended in an exception: ") + error.what());
        return kEngineOrIoFault;
    } catch (...) {
        Say("the batch ended in an exception that is not a std::exception");
        return kEngineOrIoFault;
    }
}
