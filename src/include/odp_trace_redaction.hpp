#pragma once

#include "http_types.hpp"

#include <string>

namespace erpl_web {

// What ODP requests write to a trace log: no credentials, and not whole bodies.
namespace odp_trace {

using erpl_odata::RedactHeaderValue;

// Renders a header map for a trace line with every credential redacted.
template <typename HeaderMap>
inline std::string FormatHeaders(const HeaderMap& headers, const std::string& indent = "    ") {
    std::string rendered;
    for (const auto& header : headers) {
        rendered += "\n" + indent + header.first + ": " + RedactHeaderValue(header.first, header.second);
    }
    return rendered;
}

// Caps a server-supplied body before it reaches a log or an audit row: SAP
// error bodies can be large and carry request context worth not persisting.
inline std::string TruncateBody(const std::string& body, size_t max_length = 512) {
    if (body.length() <= max_length) {
        return body;
    }
    return body.substr(0, max_length) + "... [truncated, " + std::to_string(body.length()) + " bytes total]";
}

} // namespace odp_trace
} // namespace erpl_web
