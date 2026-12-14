// logd's packets, as the guest's /dev/socket/logdw takes them (ADR-0054 step d). On Android 15, bionic's async-safe
// log (async_safe_log.cpp) and liblog's logd writer (logd_writer.cpp) send each message to logd as one datagram:
// android_log_header_t (packed: the log id, the thread, the real time as seconds and nanoseconds), then the priority,
// the tag with its zero and the message with its zero. Here the runtime writes a text packet as the lines Minato's
// liblog writes for the same message (runtime/bionic/src/liblog.cpp) to the runtime's own log.
#pragma once

#include <cstddef>
#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace apkrt::log_packet {

/// The bytes of android_log_header_t: u8 id, u16 tid, u32 seconds, u32 nanoseconds.
inline constexpr std::size_t header_size = 11;

/// The most logd reads of one packet after its header (LOGGER_ENTRY_MAX_PAYLOAD); a longer one is cut there.
inline constexpr std::size_t max_payload = 4068;

/// A text packet's priority, tag and message, views into the packet.
struct Text {
    unsigned char priority = 0;
    std::string_view tag;
    std::string_view message;
};

/// The text of `packet`, read as logd reads it (no more than max_payload after the header; a message without its
/// zero ends at the packet's end); none for what is no text: a packet of another log than main, radio, system or
/// crash (events, stats and security are binary), and one too short for its header, priority and tag, or whose tag
/// has no zero.
std::optional<Text> text_of(std::span<const unsigned char> packet);

/// `text` as liblog's logd logger writes a message: "<priority>/<tag padded to 8>: <line>\n" for each line of the
/// message, a newline at its end making no line of its own and an empty message one empty line.
std::string lines_of(const Text &text);

}  // namespace apkrt::log_packet
