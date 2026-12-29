#include "charset_converter.hpp"
#include "tracing.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <string_view>

namespace erpl_odata
{

namespace {
    // The value of the charset parameter in lower case, without quotes; empty if there is none.
    std::string CharsetOf(const std::string &content_type) {
        const auto lower = duckdb::StringUtil::Lower(content_type);
        auto at = lower.find("charset=");
        if (at == std::string::npos) {
            return {};
        }
        at += 8;
        auto name = lower.substr(at, lower.find(';', at) - at);
        name.erase(std::remove(name.begin(), name.end(), '"'), name.end());
        duckdb::StringUtil::Trim(name);
        return name;
    }

    // Binary content type patterns - use string_view for better performance
    constexpr std::array<std::string_view, 6> BINARY_PATTERNS = {{
        "application/octet-stream",
        "application/pdf",
        "image/",
        "video/",
        "audio/",
        "font/"
    }};

    // ISO-8859-15 special character mappings
    constexpr unsigned char EURO_SIGN = 0xA4;
    constexpr unsigned char BROKEN_BAR = 0xA6;
    constexpr unsigned char DIAERESIS = 0xA8;
    constexpr unsigned char ACUTE_ACCENT = 0xB4;
    constexpr unsigned char CEDILLA = 0xB8;
    constexpr unsigned char OE_LIGATURE_1 = 0xBC;
    constexpr unsigned char OE_LIGATURE_2 = 0xBD;
    constexpr unsigned char Y_WITH_DIAERESIS = 0xBE;

    // Windows-1252 special character table (0x80-0x9F)
    constexpr std::array<char32_t, 32> WINDOWS_1252_TABLE = {{
        0x20AC, 0x0081, 0x201A, 0x0192, 0x201E, 0x2026, 0x2020, 0x2021,
        0x02C6, 0x2030, 0x0160, 0x2039, 0x0152, 0x008D, 0x017D, 0x008F,
        0x0090, 0x2018, 0x2019, 0x201C, 0x201D, 0x2022, 0x2013, 0x2014,
        0x02DC, 0x2122, 0x0161, 0x203A, 0x0153, 0x009D, 0x017E, 0x0178
    }};

    // Encode a BMP Unicode code point (U+0000..U+FFFF) directly to UTF-8 without std::wstring.
    void AppendUtf8CodePoint(std::string &out, char32_t cp) {
        if (cp <= 0x7F) {
            out.push_back(static_cast<char>(cp));
        } else if (cp <= 0x7FF) {
            out.push_back(static_cast<char>(0xC0 | ((cp >> 6) & 0x1F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else {
            out.push_back(static_cast<char>(0xE0 | ((cp >> 12) & 0x0F)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        }
    }
}

CharsetConverter::CharsetConverter(const std::string& content_type)
    : charsetType(detectCharsetType(content_type))
{
    ERPL_TRACE_DEBUG("CHARSET_CONVERTER", duckdb::StringUtil::Format("Creating charset converter for content type: %s", content_type));

    // Set charset string for backward compatibility
    switch (charsetType) {
        case CharsetType::ISO8859_1:
            charset = "ISO-8859-1";
            break;
        case CharsetType::ISO8859_15:
            charset = "ISO-8859-15";
            break;
        case CharsetType::WINDOWS_1252:
            charset = "windows-1252";
            break;
        case CharsetType::UTF8:
            charset = "utf-8";
            break;
        case CharsetType::BINARY:
            charset = "binary";
            break;
        default:
            charset = "utf-8";
            break;
    }

    ERPL_TRACE_DEBUG("CHARSET_CONVERTER", duckdb::StringUtil::Format("Charset converter initialized with charset: %s", charset));
}

CharsetType CharsetConverter::detectCharsetType(const std::string& content_type) const {
    // Check for binary content types first
    if (isBinaryContentType(content_type)) {
        ERPL_TRACE_DEBUG("CHARSET_CONVERTER", "Detected binary content type, setting charset to binary");
        return CharsetType::BINARY;
    }

    const auto name = CharsetOf(content_type);
    ERPL_TRACE_DEBUG("CHARSET_CONVERTER", "Charset: " + (name.empty() ? std::string("none, taken as UTF-8") : name));
    if (name == "iso-8859-1" || name == "latin1") {
        return CharsetType::ISO8859_1;
    }
    if (name == "iso-8859-15") {
        return CharsetType::ISO8859_15;
    }
    if (name == "windows-1252") {
        return CharsetType::WINDOWS_1252;
    }
    return CharsetType::UTF8;
}

bool CharsetConverter::isBinaryContentType(const std::string& content_type) const {
    const std::string_view content_view(content_type);
    return std::any_of(BINARY_PATTERNS.begin(), BINARY_PATTERNS.end(),
        [&content_view](const std::string_view& pattern) {
            return content_view.find(pattern) != std::string_view::npos;
        });
}

std::string CharsetConverter::convert(const std::string& input) const {
    ERPL_TRACE_DEBUG("CHARSET_CONVERTER", duckdb::StringUtil::Format("Converting %d bytes using charset: %s", input.length(), charset));

    if (input.empty()) {
        ERPL_TRACE_DEBUG("CHARSET_CONVERTER", "Input is empty, returning empty string");
        return {};
    }

    // UTF-8 and binary payloads pass through directly without wstring widening.
    if (!needsConversion()) {
        return input;
    }

    return convertSingleByteToUtf8(input);
}

std::string CharsetConverter::convertSingleByteToUtf8(const std::string& input) const {
    std::string out;
    out.reserve(input.size());

    for (const unsigned char c : input) {
        if (c < 0x80) {
            out.push_back(static_cast<char>(c));
            continue;
        }
        char32_t cp = c;
        if (charsetType == CharsetType::ISO8859_15) {
            switch (c) {
                case EURO_SIGN: cp = 0x20AC; break;
                case BROKEN_BAR: cp = 0x0160; break;
                case DIAERESIS: cp = 0x0161; break;
                case ACUTE_ACCENT: cp = 0x017D; break;
                case CEDILLA: cp = 0x017E; break;
                case OE_LIGATURE_1: cp = 0x0152; break;
                case OE_LIGATURE_2: cp = 0x0153; break;
                case Y_WITH_DIAERESIS: cp = 0x0178; break;
                default: break;
            }
        } else if (charsetType == CharsetType::WINDOWS_1252 && c <= 0x9F) {
            cp = WINDOWS_1252_TABLE[c - 0x80];
        }
        AppendUtf8CodePoint(out, cp);
    }

    ERPL_TRACE_DEBUG("CHARSET_CONVERTER", "Single-byte conversion completed: " + std::to_string(input.length()) + " -> " + std::to_string(out.length()));
    return out;
}

} // namespace erpl_odata
