#pragma once

// The connection between a plugin and mpvx, seen from the plugin: a stream of bytes in each
// direction (docs/plugin-system-spec.md §5.1, §13.5). A plugin's code can't tell whether it runs as
// a program of its own or inside mpvx.

#include <memory>
#include <optional>
#include <string>
#include <string_view>

namespace mpvx::sdk {

class Transport {
public:
    virtual ~Transport() = default;
    // Waits for bytes. nullopt: mpvx has closed the connection, or close() was called.
    [[nodiscard]] virtual std::optional<std::string> read() = 0;
    // Waits until everything is written. False if nobody reads it any more. Any thread, one at a time.
    [[nodiscard]] virtual bool write(std::string_view bytes) = 0;
    virtual void close() = 0;  // ends read(). Any thread.
};

// The standard input and output. Takes both over: a stray print() or a child can't disturb the
// messages, because descriptor 1 leads to stderr from then on, and descriptor 0 to nothing.
[[nodiscard]] std::unique_ptr<Transport> pipe_transport();

// Of a plugin inside mpvx: `fd` is one end of a socket pair, whose other end mpvx uses like the
// pipes of a program. Takes `fd` over.
[[nodiscard]] std::unique_ptr<Transport> in_process_transport(int fd);

} // namespace mpvx::sdk
