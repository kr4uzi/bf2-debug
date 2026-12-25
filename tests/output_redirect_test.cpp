#include "output_redirect.h"
#include <cstdio>
#include <memory>
#include <stdexcept>
#include <string_view>
#include <vector>
#if __has_include(<print>)
#include <print>
#endif
#ifdef _WIN32
#include <io.h>
#else
#include <sys/resource.h>
#include <unistd.h>
#endif

#define CHECK(expr) do { if (!(expr)) throw std::runtime_error(#expr); } while (false)

void capture_stdout()
{
    std::vector<std::u8string> lines;
    bf2py::output_redirect redirect;
    CHECK(!redirect.start(stdout)); // A reader needs a callback.
    redirect.callback([&](std::u8string line) { lines.push_back(std::move(line)); });
    CHECK(redirect.start(stdout));
    CHECK(!redirect.start(stdout));
#ifdef __cpp_lib_print
    std::println("line {}", 1);
#else
    std::puts("line 1");
#endif
    std::fputs("\nfrag", stdout);
    std::fputs("ment\n", stdout);
    const std::u8string large(16000, u8'x');
    CHECK(std::fwrite(large.data(), 1, large.size(), stdout) == large.size());
    std::fputs("\n", stdout);
    for (int i = 0; i < 500; ++i)
        std::fprintf(stdout, "%d\n", i);
    const std::u8string_view tail = u8"unterminated \u00fc";
    CHECK(std::fwrite(tail.data(), 1, tail.size(), stdout) == tail.size());

    CHECK(redirect.stop());
    CHECK(redirect.stop());
    CHECK(lines.size() == 505);
    CHECK(lines[0] == u8"line 1");
    CHECK(lines[1].empty());
    CHECK(lines[2] == u8"fragment");
    CHECK(lines[3] == large);
    for (int i = 0; i < 500; ++i) {
        auto number = std::to_string(i);
        CHECK(lines[4 + i] == std::u8string(number.begin(), number.end()));
    }
    CHECK(lines.back() == tail);
}

void restore_and_forward()
{
    std::unique_ptr<std::FILE, int(*)(std::FILE*)> file(std::tmpfile(), std::fclose);
    CHECK(file);
    std::fputs("before", file.get());
    std::vector<std::u8string> lines;
    bool forwarded = false;
    {
        bf2py::output_redirect redirect;
        redirect.callback([&](std::u8string line) {
            lines.push_back(std::move(line));
            // The partial line is only emitted at EOF, while stop() is running.
            const int fd = redirect.output_fd();
#ifdef _WIN32
            forwarded = fd >= 0 && ::_write(fd, "!", 1) == 1;
#else
            forwarded = fd >= 0 && ::write(fd, "!", 1) == 1;
#endif
        });
        CHECK(redirect.start(file.get()));
        std::fputs("first", file.get());
        CHECK(redirect.stop());
        CHECK(forwarded && redirect.output_fd() == -1);
        forwarded = false;
        CHECK(redirect.start(file.get()));
        std::fputs("second", file.get()); // Drain on destruction too.
    }
    CHECK(forwarded);
    CHECK((lines == std::vector<std::u8string>{u8"first", u8"second"}));
    std::fputs("after", file.get());
    std::rewind(file.get());
    char contents[32]{};
    CHECK(std::fread(contents, 1, sizeof(contents), file.get()) == 13);
    CHECK(std::string_view(contents) == "before!!after");
}

#ifndef _WIN32
void pipe_failure()
{
    // Allow dup to succeed but leave no descriptors available for pipe.
    rlimit limit{};
    CHECK(::getrlimit(RLIMIT_NOFILE, &limit) == 0);
    const int slot = ::dup(STDOUT_FILENO);
    CHECK(slot != -1);
    CHECK(::close(slot) == 0);
    auto limited = limit;
    limited.rlim_cur = slot + 1;
    bf2py::output_redirect redirect;
    redirect.callback([](std::u8string) {});
    std::u8string error;
    redirect.err_callback([&](std::u8string message) { error = std::move(message); });
    CHECK(::setrlimit(RLIMIT_NOFILE, &limited) == 0);
    const bool started = redirect.start(stdout);
    CHECK(::setrlimit(RLIMIT_NOFILE, &limit) == 0);
    CHECK(!started && !error.empty());
    CHECK(redirect.output_fd() == -1);
    CHECK(::dup(STDOUT_FILENO) == slot);
    CHECK(redirect.stop());
    CHECK(::close(slot) == 0);
    CHECK(redirect.start(stdout));
    CHECK(redirect.stop());
}
#endif

int main() try {
    capture_stdout();
    restore_and_forward();
#ifndef _WIN32
    pipe_failure();
#endif
    std::puts("Output redirection passed.");
} catch (const std::exception& error) {
    std::fprintf(stderr, "Output redirection failed: %s\n", error.what());
    return 1;
}
