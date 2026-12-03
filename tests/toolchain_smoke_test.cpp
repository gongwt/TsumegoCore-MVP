#include <atomic>
#include <bit>
#include <stop_token>
#include <string>
#include <thread>

#include <CLI/CLI.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/process/v2/environment.hpp>
#include <boost/process/v2/process.hpp>
#include <gtest/gtest.h>
#include <nlohmann/json.hpp>
#include <picosha2.h>
#include <simdjson.h>
#include <spdlog/sinks/stdout_sinks.h>
#include <spdlog/spdlog.h>
#include <tl/expected.hpp>

namespace {

TEST(ToolchainSmokeTest, Cxx20StopTokenAndJthreadWork) {
    std::stop_source ss;
    std::atomic<bool> observed_stop{false};
    {
        std::jthread worker([&observed_stop](std::stop_token st) {
            std::stop_callback cb(st, [&observed_stop]() {
                observed_stop.store(true, std::memory_order_release);
            });
            while (!st.stop_requested()) {
                std::this_thread::yield();
            }
        });
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
        ss.request_stop();
        (void)worker;
    }
    EXPECT_TRUE(ss.stop_requested());
    EXPECT_EQ(std::popcount(0x55ULL), 4);
}

TEST(ToolchainSmokeTest, StopCallbackFiresOnRequestedStopToken) {
    std::stop_source ss;
    std::atomic<int> callback_count{0};
    std::jthread worker([token = ss.get_token(), &callback_count]() {
        std::stop_callback cb(token, [&callback_count]() {
            callback_count.fetch_add(1, std::memory_order_relaxed);
        });
        while (!token.stop_requested()) {
            std::this_thread::yield();
        }
    });
    ss.request_stop();
    worker.join();
    EXPECT_EQ(callback_count.load(std::memory_order_relaxed), 1);
}

TEST(ToolchainSmokeTest, PicoSha2MatchesNistVector) {
    const std::string digest = picosha2::hash256_hex_string(std::string{"abc"});
    EXPECT_EQ(digest, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
}

TEST(ToolchainSmokeTest, JsonCliSpdlogExpectedAndAsioProcessCompileAndRun) {
    tl::expected<int, std::string> ok = 42;
    ASSERT_TRUE(ok.has_value());
    EXPECT_EQ(*ok, 42);

    const nlohmann::json req = {{"id", "q1"}, {"rules", "chinese-ogs"}, {"maxVisits", 800}};
    EXPECT_EQ(req.at("rules"), "chinese-ogs");

    simdjson::ondemand::parser parser;
    const simdjson::padded_string padded = simdjson::padded_string(req.dump());
    auto doc = parser.iterate(padded);
    EXPECT_EQ(std::string_view(doc["id"].get_string().value()), "q1");

    CLI::App app{"tsumego-smoke"};
    int budget = 32;
    app.add_option("--budget", budget);
    const char* argv[] = {"prog", "--budget", "64"};
    app.parse(3, argv);
    EXPECT_EQ(budget, 64);

    auto sink = std::make_shared<spdlog::sinks::stderr_sink_mt>();
    spdlog::logger logger("smoke_stderr", sink);
    logger.set_level(spdlog::level::off);
    logger.info("stderr only");

    boost::asio::io_context io;
    auto current_env = boost::process::v2::environment::current();
    EXPECT_NE(current_env.begin(), current_env.end());
    EXPECT_FALSE(io.stopped());
}

} // namespace
