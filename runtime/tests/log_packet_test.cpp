// Checks logd's packets as log lines (log_packet.h): the lines liblog writes for the same message, the logs that are
// not text, and packets logd could not show. fixtures/java/logdw-test checks a packet's way through the socket against
// Android 15.
#include "log_packet.h"

#include "check.h"

#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace {

using apkrt::log_packet::text_of;

// The lines of `bytes`, empty for no text.
std::string lines_of(std::span<const unsigned char> bytes) {
    const auto text = text_of(bytes);
    return text ? apkrt::log_packet::lines_of(*text) : std::string();
}

// A packet as bionic's async_safe_write_log and liblog's LogdWrite send it.
std::vector<unsigned char> packet(unsigned char id, unsigned char priority, const std::string &tag,
                                  const std::string &message, bool zeros = true) {
    std::vector<unsigned char> bytes = {id, 0x34, 0x12, 1, 2, 3, 4, 5, 6, 7, 8, priority};
    bytes.insert(bytes.end(), tag.begin(), tag.end());
    bytes.push_back(0);
    bytes.insert(bytes.end(), message.begin(), message.end());
    if (zeros) bytes.push_back(0);
    return bytes;
}

TEST(a_text_packet_is_the_line_liblog_writes) {
    CHECK(lines_of(packet(0, 4, "libc", "a message")) == "I/libc    : a message\n");
    CHECK(lines_of(packet(4, 7, "libc", "Fatal signal")) == "F/libc    : Fatal signal\n");  // the crash log
    CHECK(lines_of(packet(3, 5, "a-longer-tag", "x")) == "W/a-longer-tag: x\n");
    CHECK(lines_of(packet(1, 6, "", "radio")) == "E/        : radio\n");
}

TEST(each_line_of_a_message_is_a_line_and_a_newline_at_its_end_none) {
    CHECK(lines_of(packet(0, 3, "tag", "one\ntwo\n")) == "D/tag     : one\nD/tag     : two\n");
    CHECK(lines_of(packet(0, 3, "tag", "")) == "D/tag     : \n");
    CHECK(lines_of(packet(0, 3, "tag", "\n")) == "D/tag     : \n");
}

TEST(priorities_without_a_letter_are_as_liblog_shows_them) {
    CHECK(lines_of(packet(0, 0, "t", "m")) == "?/t       : m\n");
    CHECK(lines_of(packet(0, 1, "t", "m")) == "?/t       : m\n");
    CHECK(lines_of(packet(0, 2, "t", "m")) == "V/t       : m\n");
    CHECK(lines_of(packet(0, 8, "t", "m")) == "F/t       : m\n");
    CHECK(lines_of(packet(0, 200, "t", "m")) == "F/t       : m\n");
}

TEST(binary_logs_are_no_lines) {
    CHECK(lines_of(packet(2, 4, "tag", "event")).empty());  // events
    CHECK(lines_of(packet(5, 4, "tag", "stats")).empty());
    CHECK(lines_of(packet(6, 4, "tag", "security")).empty());
    CHECK(lines_of(packet(7, 4, "tag", "kernel")).empty());
}

TEST(a_packet_logd_could_not_show_is_no_line) {
    CHECK(lines_of({}).empty());
    const auto whole = packet(0, 4, "tag", "message");
    CHECK(lines_of(std::span(whole).first(12)).empty());  // the header and the priority alone
    std::vector<unsigned char> no_zero = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 4, 't', 'a', 'g'};
    CHECK(lines_of(no_zero).empty());
}

TEST(a_message_without_its_zero_ends_at_the_packets_end) {
    CHECK(lines_of(packet(0, 4, "tag", "cut", false)) == "I/tag     : cut\n");
}

TEST(the_text_is_the_packets_priority_tag_and_message) {
    const auto bytes = packet(4, 7, "libc", "Fatal signal 11");
    const auto text = text_of(bytes);
    CHECK(text.has_value() && text->priority == 7 && text->tag == "libc" && text->message == "Fatal signal 11");
}

TEST(logd_reads_no_more_than_its_payload) {
    const std::string message(5000, 'x');
    const auto lines = lines_of(packet(0, 4, "tag", message));
    // 4068 bytes after the header: the priority, "tag" and its zero, then 4063 of the message.
    CHECK(lines == "I/tag     : " + std::string(4068 - 1 - 4, 'x') + "\n");
}

}  // namespace

int main() {
    return apk::testing::run_all();
}
