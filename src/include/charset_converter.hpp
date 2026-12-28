#pragma once

#include <string>
#include <stdexcept>

#include "duckdb.hpp"

namespace erpl_odata
{

enum class CharsetType {
    UTF8,
    ISO8859_1,
    ISO8859_15,
    WINDOWS_1252,
    BINARY,
    UNKNOWN
};

class CharsetConverter {
public:
    explicit CharsetConverter(const std::string& content_type);

    std::string convert(const std::string& input) const;
    bool needsConversion() const {
        return charsetType != CharsetType::UTF8 && charsetType != CharsetType::BINARY;
    }

private:
    CharsetType charsetType;
    std::string charset;

    std::string convertSingleByteToUtf8(const std::string& input) const;

    CharsetType detectCharsetType(const std::string& content_type) const;
    bool isBinaryContentType(const std::string& content_type) const;
};

} // namespace erpl_odata
