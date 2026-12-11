#include "JSON.h"

#include "WallpaperEngine/Data/Parsers/UserSettingParser.h"

#include <stdexcept>

using namespace WallpaperEngine::Data::JSON;
using namespace WallpaperEngine::Data::Model;
using namespace WallpaperEngine::Data::Parsers;

std::string WallpaperEngine::Data::JSON::lenientJson (const std::string& text) {
    std::string out;
    out.reserve (text.size ());
    bool inString = false;
    char previous = '\0'; // last significant character outside strings
    size_t previousAt = 0;
    // Altpaper Engine: nlohmann copies values recursively, so deeper nesting would overflow the stack
    constexpr int maxDepth = 512;
    int depth = 0;
    const auto isDigit = [] (char c) { return std::isdigit (static_cast<unsigned char> (c)) != 0; };
    for (size_t i = 0; i < text.size (); ++i) {
	const char c = text[i];
	if (inString) {
	    out += c;
	    if (c == '\\' && i + 1 < text.size ()) {
		out += text[++i];
	    } else if (c == '"') {
		inString = false;
		previous = c;
		previousAt = out.size () - 1;
	    }
	    continue;
	}
	if (std::isspace (static_cast<unsigned char> (c))) {
	    out += c;
	    continue;
	}
	// comments become spaces, newlines kept so errors still name the right line
	if (c == '/' && i + 1 < text.size () && (text[i + 1] == '/' || text[i + 1] == '*')) {
	    const bool line = text[i + 1] == '/';
	    const size_t end = line ? text.find ('\n', i) : text.find ("*/", i + 2);
	    const size_t stop = end == std::string::npos ? text.size () : (line ? end : end + 2);
	    for (; i < stop; ++i) {
		out += text[i] == '\n' ? '\n' : ' ';
	    }
	    --i;
	    continue;
	}
	if ((c == '[' || c == '{') && ++depth > maxDepth) {
	    throw std::runtime_error ("JSON is nested more than 512 levels deep");
	}
	if (c == ']' || c == '}') {
	    --depth;
	}
	// "[1, 2,]"
	if ((c == ']' || c == '}') && previous == ',') {
	    out[previousAt] = ' ';
	}
	// "[0,01]"
	if (c == '0' && i + 1 < text.size () && isDigit (text[i + 1])
	    && (previous == '[' || previous == ',' || previous == ':' || previous == '-')) {
	    continue;
	}
	// {Color":0}
	if (std::isalpha (static_cast<unsigned char> (c)) && (previous == '{' || previous == ',')) {
	    const size_t end = text.find_first_of ("\"{}[],:", i);
	    if (end != std::string::npos && text[end] == '"') {
		const size_t colon = text.find_first_not_of (" \t\r\n", end + 1);
		if (colon != std::string::npos && text[colon] == ':') {
		    out += '"';
		    inString = true;
		    out += c;
		    continue;
		}
	    }
	}
	out += c;
	previous = c;
	previousAt = out.size () - 1;
	inString = c == '"';
    }
    return out;
}

UserSettingUniquePtr JsonExtensions::user (const std::string& key, const Properties& properties) const {
    const auto value = this->require (key, "User setting without default value must be present");

    return UserSettingParser::parse (value, properties);
}

UserSettingUniquePtr JsonExtensions::color (const std::string& key, const Properties& properties) const {
    const auto value = this->require (key, "User setting without default value must be present");

    return UserSettingParser::parse (value, properties, true);
}
