#pragma once
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace util {

std::string sha1(const std::string& data);    // returns the raw 20 bytes
std::string base64(const std::string& data);

std::string to_lower(std::string s);
std::string trim(const std::string& s);
std::vector<std::string> split(const std::string& s, char delim);   // keeps empty pieces, like Python's str.split

std::string html_escape(const std::string& s);
std::string json_escape(const std::string& s);
std::string url_decode(const std::string& s);
std::map<std::string, std::string> parse_form(const std::string& body);   // application/x-www-form-urlencoded

// Strict parsers: whole string must be a number (surrounding spaces allowed). No exceptions.
std::optional<long long> parse_int(const std::string& s);
std::optional<double> parse_double(const std::string& s);
bool is_digits(const std::string& s);

// Remove control characters and anything in `also_remove`; cap the length.
std::string sanitize(const std::string& s, size_t max_len, const std::string& also_remove = "");

}  // namespace util
