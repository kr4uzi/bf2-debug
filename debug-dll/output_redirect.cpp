#include "output_redirect.h"
#include <cerrno>
#include <string_view>
#include <system_error>

#ifdef _WIN32
#include <io.h>
#include <fcntl.h>
#define close _close
#define read _read
#define dup _dup
#define dup2 _dup2
#define fileno _fileno
#else
#include <unistd.h>
#endif
using namespace bf2py;

namespace {
    int replace_fd(int source, int target)
    {
        // Success is zero on Windows and the target descriptor on POSIX.
        int result;
        do {
            result = ::dup2(source, target);
        } while (result == -1 && errno == EINTR);
        return result;
    }
}

output_redirect::~output_redirect()
{
    stop();
}

bool output_redirect::fail(int error)
{
    return fail(std::generic_category().message(error));
}

bool output_redirect::fail(std::string_view message)
{
    if (_err_callback)
        _err_callback(std::u8string(message.begin(), message.end()));
    return false;
}

bool output_redirect::start(std::FILE* out)
{
    if (!out || !_callback || _out)
        return false;

    const int fd = ::fileno(out);
    if (fd < 0) // The Windows CRT also returns -2 for an unattached console.
        return fail(EBADF);
    if (std::fflush(out) != 0)
        return fail(errno);

    _out_alias_fd = ::dup(fd);
    if (_out_alias_fd == -1)
        return fail(errno);

    int pipe_fd[2];
#ifdef _WIN32
    if (::_pipe(pipe_fd, 4096, _O_BINARY | _O_NOINHERIT) == -1) {
#else
    if (::pipe(pipe_fd) == -1) {
#endif
        const int error = errno;
        ::close(std::exchange(_out_alias_fd, -1));
        return fail(error);
    }

    // Start the reader before changing the stream. No writer can get stuck
    // in a full pipe if thread creation fails.
    _read_fd = pipe_fd[0];
    try {
        _reader = std::thread(&output_redirect::read_lines, this);
    } catch (const std::exception& e) {
        ::close(pipe_fd[1]);
        stop();
        return fail(e.what());
    }

    const int result = replace_fd(pipe_fd[1], fd);
    const int error = errno;
    ::close(pipe_fd[1]); // Only the redirected stream should keep the pipe open.
    if (result == -1) {
        stop();
        return fail(error);
    }
    _out = out;
    return true;
}

void output_redirect::read_lines()
{
    std::u8string line;
    char8_t buffer[4096];
    for (;;) {
        const auto count = ::read(_read_fd, buffer, sizeof(buffer));
        if (count == -1 && errno == EINTR)
            continue;
        if (count <= 0) {
            if (count == -1)
                _read_error = errno;
            break;
        }

        std::u8string_view chunk(buffer, static_cast<std::size_t>(count));
        while (!chunk.empty()) {
            const auto end = chunk.find(u8'\n');
            line.append(chunk.substr(0, end));
            if (end == chunk.npos)
                break;
            _callback(std::move(line));
            line.clear();
            chunk.remove_prefix(end + 1);
        }
    }
    if (!line.empty())
        _callback(std::move(line));
}

bool output_redirect::stop()
{
    int error = 0;
    if (_out) {
        if (std::fflush(_out) != 0)
            error = errno;
        const int fd = ::fileno(_out);
        if (replace_fd(_out_alias_fd, fd) == -1) {
            error = errno;
            ::close(fd); // A failed restore must not leave the reader waiting for EOF.
        }
        _out = nullptr;
    }

    // Restoring the stream closes the last writer. Drain to EOF and keep
    // output_fd() valid until even the last forwarding callback has returned.
    if (_reader.joinable())
        _reader.join();
    if (_read_error)
        error = std::exchange(_read_error, 0);
    if (_read_fd != -1 && ::close(std::exchange(_read_fd, -1)) == -1)
        error = errno;
    if (_out_alias_fd != -1 && ::close(std::exchange(_out_alias_fd, -1)) == -1)
        error = errno;
    return !error || fail(error);
}
