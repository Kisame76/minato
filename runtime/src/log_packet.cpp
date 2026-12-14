// logd's packets as log lines (log_packet.h).
#include "log_packet.h"

#include <algorithm>
#include <cstring>

namespace apkrt::log_packet {

namespace {

// LOG_ID_MAIN, LOG_ID_RADIO, LOG_ID_SYSTEM and LOG_ID_CRASH: the logs whose messages are text.
bool is_text_log(unsigned char id) { return id == 0 || id == 1 || id == 3 || id == 4; }

// As liblog's priority_character: UNKNOWN and DEFAULT have none, SILENT and above are fatal.
char priority_character(unsigned char priority) {
    static constexpr char characters[] = "??VDIWEF";
    return priority < 8 ? characters[priority] : 'F';
}

}  // namespace

std::optional<Text> text_of(std::span<const unsigned char> packet) {
    if (packet.size() < header_size + 2 || !is_text_log(packet[0])) return std::nullopt;
    const auto payload = packet.subspan(header_size, std::min(packet.size() - header_size, max_payload));
    const auto *text = reinterpret_cast<const char *>(payload.data() + 1);
    const std::size_t left = payload.size() - 1;
    const auto *tag_end = static_cast<const char *>(std::memchr(text, '\0', left));
    if (tag_end == nullptr) return std::nullopt;
    const std::string_view tag(text, static_cast<std::size_t>(tag_end - text));
    const std::string_view message(tag_end + 1, left - tag.size() - 1);
    return Text{.priority = payload[0], .tag = tag, .message = message.substr(0, message.find('\0'))};
}

std::string lines_of(const Text &text) {
    std::string prefix(1, priority_character(text.priority));
    prefix += '/';
    prefix += text.tag;
    if (text.tag.size() < 8) prefix.append(8 - text.tag.size(), ' ');
    prefix += ": ";
    std::string lines;
    std::string_view message = text.message;
    do {
        const auto end = message.find('\n');
        lines += prefix;
        lines += message.substr(0, end);
        lines += '\n';
        message.remove_prefix(end == std::string_view::npos ? message.size() : end + 1);
    } while (!message.empty());
    return lines;
}

}  // namespace apkrt::log_packet
