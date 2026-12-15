// T5.1: the stand-in engine of eval_cli_test.
//
// Started the way the client starts KataGo (`analysis -config <file> -model <file>`), it prints the banner
// of v1.18.2 and then does what the first line of its config file names:
//   quiet           says it is ready and reads its stdin to the end; a request ends it (code 9)
//   exit-at-start   ends (code 3) after the version line, before the line that says it is ready
//   exit-on-query   says it is ready and ends (code 7) at the first request
// In every case it first puts a file beside its config, `<config>.started`: the test's proof that an engine
// was started at all, where the command line need not start one.
//
// It links nothing but the C++ runtime, so it starts anywhere and its hash is quickly taken.

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <string_view>
#include <vector>

namespace fs = std::filesystem;

namespace {

[[noreturn]] int End(const int code) {
    std::fflush(stdout);
    std::fflush(stderr);
    std::_Exit(code);
}

} // namespace

int main(const int argc, const char* const* argv) {
    const std::vector<std::string_view> arguments(argv + 1, argv + argc);
    fs::path config;
    for (std::size_t index = 0; index + 1U < arguments.size(); ++index) {
        if (arguments[index] == "-config") {
            config = fs::path(std::string(arguments[index + 1U]));
        }
    }
    if (config.empty()) {
        std::fprintf(stderr, "stand-in engine: no -config was given\n");
        return 2;
    }
    std::string behaviour = "quiet";
    {
        std::ifstream file(config, std::ios::binary);
        std::string first;
        std::getline(file, first);
        constexpr std::string_view kNamed = "# tsumego-eval stand-in: ";
        if (first.starts_with(kNamed)) {
            behaviour = first.substr(kNamed.size());
        }
    }
    {
        fs::path markerPath = config;
        markerPath += ".started";
        std::ofstream marker(markerPath, std::ios::binary);
        marker << behaviour << '\n';
    }

    // The banner of the real engine: every line on stderr, behind a timestamp.
    const auto say = [](const std::string_view line) {
        std::fprintf(stderr, "2026-12-14 09:12:31+0800: %.*s\n", static_cast<int>(line.size()), line.data());
    };
    say("Running with following config:");
    say("reportAnalysisWinratesAs = BLACK");
    say("ignorePreRootHistory = false");
    say("ignoreAllHistory = false");
    say("KataGo v1.18.2");
    std::fflush(stderr);
    if (behaviour == "exit-at-start") {
        End(3);
    }
    say("Started, ready to begin handling requests");
    std::fflush(stderr);

    std::string line;
    while (std::getline(std::cin, line)) {
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        if (!line.empty()) {
            // A request. quiet was asked for a batch that needs none.
            End(behaviour == "exit-on-query" ? 7 : 9);
        }
    }
    End(0);
}
