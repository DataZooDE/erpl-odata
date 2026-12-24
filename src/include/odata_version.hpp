#pragma once

// A header of its own, without includes: http_types.hpp has `using namespace duckdb;` at global scope, which a file that needs only
// this enum must not get.

namespace erpl_web {

enum class ODataVersion {
	UNKNOWN,
	V2,
	V4
};

} // namespace erpl_web
