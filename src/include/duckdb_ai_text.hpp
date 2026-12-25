#pragma once

#include "duckdb/common/string_util.hpp"

#include <string>

namespace duckdb {
namespace duckdb_ai {

//! Small ASCII helpers shared by the provider sources. std::isspace() and std::tolower() follow the locale of the
//! process. In Python on macOS, they take the last byte of "à" for a space.

inline std::string LowerAscii(const std::string &input) {
	return StringUtil::Lower(input);
}

inline std::string TrimAscii(std::string value) {
	StringUtil::Trim(value);
	return value;
}

inline bool IsBlank(const std::string &value) {
	return value.find_first_not_of(" \t\r\n") == std::string::npos;
}

inline std::string TrimTrailingSlash(std::string value) {
	while (value.size() > 1 && value.back() == '/') {
		value.pop_back();
	}
	return value;
}

inline bool StartsWith(const std::string &value, const std::string &prefix) {
	return value.size() >= prefix.size() && value.compare(0, prefix.size(), prefix) == 0;
}

//! Where the path of a URL ends and its query or fragment starts. "?api-version=..." stays at the end of a request URL.
inline size_t UrlPathEnd(const std::string &url) {
	auto position = url.find_first_of("?#");
	return position == std::string::npos ? url.size() : position;
}

inline bool EndsWith(const std::string &value, const std::string &suffix) {
	return value.size() >= suffix.size() && value.compare(value.size() - suffix.size(), suffix.size(), suffix) == 0;
}

} // namespace duckdb_ai
} // namespace duckdb
