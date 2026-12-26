// aparcel_test's stand-in for libutils' utils/String8.h on the host: what minato_parcel.cpp takes of it.
#pragma once

#include <stddef.h>

#include <string>

namespace android {

class String8 {
public:
    String8() = default;
    String8(const char16_t* text, size_t length) {
        for (size_t i = 0; i < length; i++) mText.push_back(static_cast<char>(text[i] < 0x80 ? text[i] : '?'));
    }
    void setTo(const char* text, size_t length) { mText.assign(text, length); }
    const char* c_str() const { return mText.c_str(); }
    size_t size() const { return mText.size(); }

private:
    std::string mText;
};

}  // namespace android
