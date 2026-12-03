#include "quark/utils/JsonParser.h"

#include <algorithm>
#include <cerrno>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

QUARK_BEGIN_NAMESPACE

namespace {

// Reads the whole file into buf, leaving at least `padding` bytes of capacity after its size. One read
// pass into the final buffer: the size from fstat() sizes it, and it grows only if the file does
// (or for files without a size, e.g. a pipe).
bool read_file(const char* path, std::string& buf, size_t padding) {
    const int fd = ::open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return false;
    }
    struct stat st{};
    const size_t hint = ::fstat(fd, &st) == 0 && S_ISREG(st.st_mode) ? static_cast<size_t>(st.st_size) : 0;

    // +1: room for the read that sees end of file, so a regular file never regrows
    buf.resize(std::max<size_t>(hint + 1, 4096) + padding);
    size_t used = 0;
    for (;;) {
        if (buf.size() - used <= padding) {
            buf.resize(buf.size() * 2);
        }
        const ssize_t n = ::read(fd, buf.data() + used, buf.size() - used - padding);
        if (n > 0) {
            used += static_cast<size_t>(n);
        } else if (n == 0) {
            break;
        } else if (errno != EINTR) {
            const int saved = errno;  // close() may overwrite it
            ::close(fd);
            buf.clear();
            errno = saved;
            return false;
        }
    }
    ::close(fd);
    buf.resize(used);  // shrinking keeps the capacity, so the padding is still there
    return true;
}

}  // namespace

simdjson::simdjson_result<simdjson::ondemand::document> JsonParser::parse_file(const char* path) {
    if (!read_file(path, json_buf_, kPadding)) {
        return simdjson::IO_ERROR;
    }
    return json_parser_.iterate(padded_buf());
}

QUARK_END_NAMESPACE
