#include "JSON.h"

#include "WallpaperEngine/Data/Parsers/UserSettingParser.h"

using namespace WallpaperEngine::Data::JSON;
using namespace WallpaperEngine::Data::Model;
using namespace WallpaperEngine::Data::Parsers;

std::string WallpaperEngine::Data::JSON::withoutTrailingCommas (std::string text) {
    bool inString = false;
    size_t comma = std::string::npos; // last comma with only whitespace after it
    for (size_t i = 0; i < text.size (); ++i) {
	const char c = text[i];
	if (inString) {
	    if (c == '\\') {
		++i;
	    } else if (c == '"') {
		inString = false;
	    }
	    continue;
	}
	if (std::isspace (static_cast<unsigned char> (c))) {
	    continue;
	}
	if ((c == ']' || c == '}') && comma != std::string::npos) {
	    text[comma] = ' ';
	}
	comma = c == ',' ? i : std::string::npos;
	inString = c == '"';
    }
    return text;
}

UserSettingUniquePtr JsonExtensions::user (const std::string& key, const Properties& properties) const {
    const auto value = this->require (key, "User setting without default value must be present");

    return UserSettingParser::parse (value, properties);
}

UserSettingUniquePtr JsonExtensions::color (const std::string& key, const Properties& properties) const {
    const auto value = this->require (key, "User setting without default value must be present");

    return UserSettingParser::parse (value, properties, true);
}
