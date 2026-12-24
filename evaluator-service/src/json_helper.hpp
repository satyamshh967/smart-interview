#pragma once

#include <string>
#include <vector>
#include <map>
#include <sstream>
#include <cctype>
#include <iostream>

namespace SimpleJson {

inline std::string escapeString(const std::string& str) {
    std::string out;
    for (char c : str) {
        if (c == '"') out += "\\\"";
        else if (c == '\\') out += "\\\\";
        else if (c == '\b') out += "\\b";
        else if (c == '\f') out += "\\f";
        else if (c == '\n') out += "\\n";
        else if (c == '\r') out += "\\r";
        else if (c == '\t') out += "\\t";
        else if (static_cast<unsigned char>(c) < 0x20) {
            // Any other control character is invalid inside a JSON string
            const char* hex = "0123456789abcdef";
            out += "\\u00";
            out += hex[(c >> 4) & 0xf];
            out += hex[c & 0xf];
        }
        else out += c;
    }
    return out;
}

/** Index of the quote that closes the string opened at `open`, or json.length() if it never closes. */
inline size_t stringEnd(const std::string& json, size_t open) {
    size_t i = open + 1;
    while (i < json.length() && json[i] != '"') {
        i += json[i] == '\\' ? 2 : 1;
    }
    return i < json.length() ? i : json.length();
}

/** Parses the 4 hex digits at `pos`. Returns -1 if they aren't there. */
inline int parseHex4(const std::string& str, size_t pos) {
    if (pos + 4 > str.length()) return -1;
    int value = 0;
    for (size_t i = pos; i < pos + 4; ++i) {
        const char c = str[i];
        value <<= 4;
        if (c >= '0' && c <= '9') value |= c - '0';
        else if (c >= 'a' && c <= 'f') value |= c - 'a' + 10;
        else if (c >= 'A' && c <= 'F') value |= c - 'A' + 10;
        else return -1;
    }
    return value;
}

inline void appendUtf8(std::string& out, unsigned cp) {
    if (cp < 0x80) {
        out += static_cast<char>(cp);
    } else if (cp < 0x800) {
        out += static_cast<char>(0xC0 | (cp >> 6));
        out += static_cast<char>(0x80 | (cp & 0x3F));
    } else if (cp < 0x10000) {
        out += static_cast<char>(0xE0 | (cp >> 12));
        out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
        out += static_cast<char>(0x80 | (cp & 0x3F));
    } else {
        out += static_cast<char>(0xF0 | (cp >> 18));
        out += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
        out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
        out += static_cast<char>(0x80 | (cp & 0x3F));
    }
}

inline std::string unescapeString(const std::string& str) {
    std::string out;
    for (size_t i = 0; i < str.length(); ++i) {
        if (str[i] == '\\' && i + 1 < str.length()) {
            char next = str[++i];
            if (next == '"') out += '"';
            else if (next == '\\') out += '\\';
            else if (next == 'n') out += '\n';
            else if (next == 'r') out += '\r';
            else if (next == 't') out += '\t';
            else if (next == 'b') out += '\b';
            else if (next == 'f') out += '\f';
            else if (next == 'u' && parseHex4(str, i + 1) >= 0) {
                unsigned cp = static_cast<unsigned>(parseHex4(str, i + 1));
                i += 4;
                if (cp >= 0xD800 && cp < 0xE000) {
                    // Surrogates are only valid as a high + low pair
                    const int low = (cp < 0xDC00 && str.compare(i + 1, 2, "\\u") == 0) ? parseHex4(str, i + 3) : -1;
                    if (low >= 0xDC00 && low < 0xE000) {
                        cp = 0x10000 + ((cp - 0xD800) << 10) + (static_cast<unsigned>(low) - 0xDC00);
                        i += 6;
                    } else {
                        cp = 0xFFFD;
                    }
                }
                appendUtf8(out, cp);
            }
            else out += next;
        } else {
            out += str[i];
        }
    }
    return out;
}

// Simple key extractor from JSON string
inline std::string extractString(const std::string& json, const std::string& key) {
    std::string searchKey = "\"" + key + "\"";
    size_t pos = json.find(searchKey);
    if (pos == std::string::npos) return "";

    pos = json.find(':', pos + searchKey.length());
    if (pos == std::string::npos) return "";

    size_t start = json.find('"', pos);
    if (start == std::string::npos) return "";

    size_t end = stringEnd(json, start);
    return unescapeString(json.substr(start + 1, end - start - 1));
}

inline int extractInt(const std::string& json, const std::string& key, int defaultVal = 0) {
    std::string searchKey = "\"" + key + "\"";
    size_t pos = json.find(searchKey);
    if (pos == std::string::npos) return defaultVal;

    pos = json.find(':', pos + searchKey.length());
    if (pos == std::string::npos) return defaultVal;

    size_t start = json.find_first_not_of(" \t\r\n", pos + 1);
    if (start == std::string::npos) return defaultVal;

    size_t end = json.find_first_of(",}\r\n", start);
    std::string valStr = json.substr(start, end - start);
    try {
        return std::stoi(valStr);
    } catch (...) {
        return defaultVal;
    }
}

struct ParsedTestCase {
    std::string id;
    std::string input;
    std::string expectedOutput;
    bool isHidden = false;
};

inline std::vector<ParsedTestCase> extractTestCases(const std::string& json) {
    std::vector<ParsedTestCase> cases;
    size_t keyPos = json.find("\"testCases\"");
    if (keyPos == std::string::npos) return cases;

    size_t arrayStart = json.find('[', keyPos);
    if (arrayStart == std::string::npos) return cases;

    // Find matching ']' for arrayStart, skipping strings
    size_t arrayEnd = std::string::npos;
    int bracketDepth = 0;
    for (size_t i = arrayStart; i < json.length(); ++i) {
        if (json[i] == '"') {
            i = stringEnd(json, i);
        } else {
            if (json[i] == '[') bracketDepth++;
            else if (json[i] == ']') {
                bracketDepth--;
                if (bracketDepth == 0) {
                    arrayEnd = i;
                    break;
                }
            }
        }
    }
    if (arrayEnd == std::string::npos) arrayEnd = json.length();

    // Extract each top-level object '{ ... }' within [arrayStart, arrayEnd]
    size_t cur = arrayStart + 1;
    while (cur < arrayEnd) {
        size_t objStart = std::string::npos;
        for (size_t i = cur; i < arrayEnd; ++i) {
            if (json[i] == '"') {
                i = stringEnd(json, i);
            } else if (json[i] == '{') {
                objStart = i;
                break;
            }
        }
        if (objStart == std::string::npos) break;

        size_t objEnd = std::string::npos;
        int braceDepth = 0;
        for (size_t i = objStart; i < arrayEnd; ++i) {
            if (json[i] == '"') {
                i = stringEnd(json, i);
            } else {
                if (json[i] == '{') braceDepth++;
                else if (json[i] == '}') {
                    braceDepth--;
                    if (braceDepth == 0) {
                        objEnd = i;
                        break;
                    }
                }
            }
        }
        if (objEnd == std::string::npos) break;

        std::string objStr = json.substr(objStart, objEnd - objStart + 1);

        ParsedTestCase tc;
        tc.id = extractString(objStr, "id");
        if (tc.id.empty()) {
            tc.id = std::to_string(cases.size() + 1);
        }
        tc.input = extractString(objStr, "input");
        tc.expectedOutput = extractString(objStr, "expectedOutput");
        tc.isHidden = (objStr.find("\"isHidden\":true") != std::string::npos ||
                       objStr.find("\"isHidden\": true") != std::string::npos);

        cases.push_back(tc);
        cur = objEnd + 1;
    }

    return cases;
}

} // namespace SimpleJson
