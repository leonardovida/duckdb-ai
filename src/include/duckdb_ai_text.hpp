#pragma once

#include <algorithm>
#include <cctype>
#include <string>

namespace duckdb {
namespace duckdb_ai {

//! Small ASCII helpers shared by the provider sources.

inline std::string LowerAscii(std::string input) {
	std::transform(input.begin(), input.end(), input.begin(),
	               [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
	return input;
}

inline std::string TrimAscii(const std::string &value) {
	size_t start = 0;
	while (start < value.size() && std::isspace(static_cast<unsigned char>(value[start]))) {
		start++;
	}
	size_t end = value.size();
	while (end > start && std::isspace(static_cast<unsigned char>(value[end - 1]))) {
		end--;
	}
	return value.substr(start, end - start);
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
