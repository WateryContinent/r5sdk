#pragma once

// Character persistence helpers are independent of the engine so registry
// compatibility can be checked without starting the game.
#include <algorithm>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace ModCharacters
{
struct Definition
{
    std::string asset;
    uint32_t guid = 0;
};

struct Registry
{
    unsigned int pdefVersion = 0;
    std::vector<std::string> keys;
    std::vector<Definition> characters;
};

inline constexpr const char* PERSISTENCE_KEY = "__sdk_character_persistence";

inline bool Fail(std::string& error, const std::string& message)
{
    error = message;
    return false;
}

inline bool ParseNumber(const std::string& text, uint32_t& value)
{
    if (text.empty())
        return false;
    uint32_t number = 0;
    for (const char c : text)
    {
        // ItemFlavor_GetGUIDString formats a signed script integer.
        if (c < '0' || c > '9' || number > (0x7fffffffU - (c - '0')) / 10)
            return false;
        number = number * 10 + (c - '0');
    }
    value = number;
    return number != 0;
}

inline std::string FlavorKey(const uint32_t guid)
{
    const std::string number = std::to_string(guid);
    return "SAID" + std::string(11 - number.size(), '0') + number;
}

inline bool ValidAsset(const std::string& asset)
{
    if (asset.size() > 260 || asset.compare(0, 9, "settings/") != 0 ||
        asset.size() <= 14 || asset.compare(asset.size() - 5, 5, ".rpak") != 0 ||
        asset.find("..") != std::string::npos || asset.find("//") != std::string::npos)
        return false;
    for (const char c : asset)
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
            c == '_' || c == '-' || c == '/' || c == '.'))
            return false;
    return true;
}

inline bool ValidKey(const std::string& key)
{
    uint32_t guid = 0;
    return key.size() == 15 && key.compare(0, 4, "SAID") == 0 &&
        ParseNumber(key.substr(4), guid) && key == FlavorKey(guid);
}

inline bool AddDefinition(std::vector<Definition>& definitions, const Definition& definition,
    std::string& error)
{
    if (!ValidAsset(definition.asset) || !definition.guid || definition.guid > 0x7fffffffU)
        return Fail(error, "invalid character asset or ItemFlavor GUID: " + definition.asset);
    for (const Definition& existing : definitions)
    {
        if (existing.asset == definition.asset && existing.guid == definition.guid)
            return true;
        if (existing.asset == definition.asset || existing.guid == definition.guid)
            return Fail(error, "conflicting character asset/GUID: " + definition.asset +
                " (" + std::to_string(definition.guid) + ") versus " + existing.asset +
                " (" + std::to_string(existing.guid) + ")");
    }
    definitions.push_back(definition);
    return true;
}

struct Token
{
    std::string text;
    size_t begin;
    size_t end;
};

struct VdfToken : Token
{
    bool control = false;
};

inline bool VdfTokens(const std::string& text, std::vector<VdfToken>& tokens, std::string& error)
{
    tokens.clear();
    for (size_t i = 0; i < text.size();)
    {
        if (text[i] == ' ' || text[i] == '\t' || text[i] == '\r' || text[i] == '\n')
            ++i;
        else if (text.compare(i, 2, "//") == 0)
        {
            const size_t end = text.find('\n', i);
            i = end == std::string::npos ? text.size() : end + 1;
        }
        else if (text.compare(i, 2, "/*") == 0)
        {
            const size_t end = text.find("*/", i + 2);
            if (end == std::string::npos)
                return Fail(error, "unterminated VDF comment");
            i = end + 2;
        }
        else
        {
            VdfToken token;
            token.begin = i;
            if (text[i] == '{' || text[i] == '}')
            {
                token.control = true;
                token.text = text.substr(i++, 1);
            }
            else if (text[i] == '"')
            {
                ++i;
                while (i < text.size() && text[i] != '"')
                {
                    if (text[i] == '\\' && i + 1 < text.size() && (text[i + 1] == '"' || text[i + 1] == '\\'))
                        ++i;
                    token.text += text[i++];
                }
                if (i == text.size())
                    return Fail(error, "unterminated VDF string");
                ++i;
            }
            else
            {
                while (i < text.size() && text[i] != ' ' && text[i] != '\t' && text[i] != '\r' &&
                    text[i] != '\n' && text[i] != '{' && text[i] != '}' && text[i] != '"' &&
                    text.compare(i, 2, "//") != 0 && text.compare(i, 2, "/*") != 0)
                    token.text += text[i++];
            }
            token.end = i;
            tokens.push_back(token);
        }
    }
    return true;
}

inline bool SameName(const std::string& left, const std::string& right)
{
    if (left.size() != right.size())
        return false;
    for (size_t i = 0; i < left.size(); ++i)
    {
        const char a = left[i] >= 'A' && left[i] <= 'Z' ? left[i] + ('a' - 'A') : left[i];
        const char b = right[i] >= 'A' && right[i] <= 'Z' ? right[i] + ('a' - 'A') : right[i];
        if (a != b)
            return false;
    }
    return true;
}

// KeyValues normally requires a value after each leaf. Normalize only this
// root-level section in memory so authors can write the requested path-only list.
inline bool NormalizeCharacterList(const std::string& source, std::string& normalized, std::string& error)
{
    error.clear();
    std::vector<VdfToken> tokens;
    if (!VdfTokens(source, tokens, error))
        return false;
    std::vector<size_t> insertions;
    int depth = 0;
    bool found = false;
    for (size_t i = 0; i < tokens.size(); ++i)
    {
        const VdfToken& token = tokens[i];
        if (token.control)
        {
            depth += token.text == "{" ? 1 : -1;
            if (depth < 0)
                return Fail(error, "unbalanced VDF braces");
            continue;
        }
        if (depth != 1)
            continue;
        if (!SameName(token.text, "CustomCharacters"))
        {
            // Skip ordinary values, which can themselves contain the section
            // name. Only a root-level key declares a character list.
            if (i + 1 < tokens.size() && !tokens[i + 1].control)
                ++i;
            continue;
        }
        if (found || ++i >= tokens.size() || !tokens[i].control || tokens[i].text != "{")
            return Fail(error, "CustomCharacters must be one root-level list");
        found = true;
        while (++i < tokens.size() && !(tokens[i].control && tokens[i].text == "}"))
        {
            const VdfToken& asset = tokens[i];
            if (asset.control || !ValidAsset(asset.text) || i + 1 == tokens.size())
                return Fail(error, "invalid CustomCharacters asset path: " + asset.text);
            const VdfToken& next = tokens[i + 1];
            if ((next.control && next.text == "}") || (!next.control && ValidAsset(next.text)))
                insertions.push_back(asset.end);
            else if (!next.control && next.text == "1")
                ++i; // Also accept ordinary KeyValues path/value syntax.
            else if (next.control && next.text == "{")
            {
                // Older declarations can still be read; their GUID is no longer
                // used. Resolve the actual settings ID from the packed asset.
                int nested = 1;
                ++i;
                while (nested && i + 1 < tokens.size())
                {
                    ++i;
                    if (tokens[i].control)
                        nested += tokens[i].text == "{" ? 1 : -1;
                }
                if (nested)
                    return Fail(error, "unterminated character declaration");
            }
            else
                return Fail(error, "CustomCharacters entries need only a settings asset path");
        }
        if (i == tokens.size())
            return Fail(error, "unterminated CustomCharacters list");
    }
    if (depth != 0)
        return Fail(error, "unbalanced VDF braces");
    normalized = source;
    for (auto i = insertions.rbegin(); i != insertions.rend(); ++i)
        normalized.insert(*i, " \"1\"");
    return true;
}

inline bool CharacterEnum(const std::string& pdef, std::vector<std::string>& keys,
    size_t& bodyBegin, size_t& bodyEnd, std::string& error)
{
    error.clear();
    std::vector<Token> tokens;
    for (size_t i = 0; i < pdef.size();)
    {
        if (pdef[i] == ' ' || pdef[i] == '\t' || pdef[i] == '\r' || pdef[i] == '\n')
            ++i;
        else if (pdef.compare(i, 2, "//") == 0)
        {
            const size_t end = pdef.find('\n', i);
            i = end == std::string::npos ? pdef.size() : end + 1;
        }
        else if (pdef.compare(i, 2, "/*") == 0)
        {
            const size_t end = pdef.find("*/", i + 2);
            if (end == std::string::npos)
                return Fail(error, "unterminated pdef comment");
            i = end + 2;
        }
        else
        {
            const size_t begin = i;
            while (i < pdef.size() && pdef[i] != ' ' && pdef[i] != '\t' &&
                pdef[i] != '\r' && pdef[i] != '\n' &&
                pdef.compare(i, 2, "//") != 0 && pdef.compare(i, 2, "/*") != 0)
                ++i;
            tokens.push_back({pdef.substr(begin, i - begin), begin, i});
        }
    }
    keys.clear();
    bool found = false;
    for (size_t i = 0; i + 1 < tokens.size(); ++i)
    {
        if (tokens[i].text != "$ENUM_START" || tokens[i + 1].text != "eCharacterFlavor")
            continue;
        if (found)
            return Fail(error, "duplicate eCharacterFlavor enum");
        found = true;
        bodyBegin = tokens[++i].end;
        bool ended = false;
        while (++i < tokens.size())
        {
            const Token& token = tokens[i];
            if (token.text == "$ENUM_END")
            {
                bodyEnd = token.begin;
                ended = true;
                break;
            }
            if (!ValidKey(token.text) || std::find(keys.begin(), keys.end(), token.text) != keys.end())
                return Fail(error, "invalid or duplicate eCharacterFlavor entry: " + token.text);
            keys.push_back(token.text);
        }
        if (!ended || keys.empty())
            return Fail(error, "empty or unterminated eCharacterFlavor enum");
    }
    return found || Fail(error, "pdef has no eCharacterFlavor enum");
}

inline bool ReadRegistry(const std::string& text, Registry& registry, std::string& error)
{
    error.clear();
    registry = Registry();
    std::vector<VdfToken> tokens;
    if (!VdfTokens(text, tokens, error))
        return false;
    if (tokens.size() < 4 || tokens[0].control || !SameName(tokens[0].text, PERSISTENCE_KEY) ||
        !tokens[1].control || tokens[1].text != "{")
        return Fail(error, "invalid character persistence VDF section");
    bool hasVersion = false, hasFlavors = false, hasCharacters = false;
    size_t i = 2;
    while (i < tokens.size() && !(tokens[i].control && tokens[i].text == "}"))
    {
        const std::string field = tokens[i++].text;
        if (SameName(field, "pdefVersion"))
        {
            if (hasVersion || i == tokens.size() || tokens[i].control ||
                !ParseNumber(tokens[i++].text, registry.pdefVersion) || registry.pdefVersion > 65535)
                return Fail(error, "invalid character persistence version");
            hasVersion = true;
            continue;
        }
        const bool flavors = SameName(field, "flavors");
        if ((!flavors && !SameName(field, "characters")) || (flavors ? hasFlavors : hasCharacters) ||
            i == tokens.size() || !tokens[i].control || tokens[i++].text != "{")
            return Fail(error, "invalid or repeated character persistence field: " + field);
        if (flavors) hasFlavors = true; else hasCharacters = true;
        while (i < tokens.size() && !(tokens[i].control && tokens[i].text == "}"))
        {
            if (tokens[i].control || i + 1 >= tokens.size() || tokens[i + 1].control)
                return Fail(error, "truncated character persistence entry");
            const std::string name = tokens[i++].text;
            const std::string value = tokens[i++].text;
            if (flavors)
            {
                if (value != "1" || !ValidKey(name) || std::find(registry.keys.begin(), registry.keys.end(), name) != registry.keys.end())
                    return Fail(error, "invalid or duplicate reserved character key: " + name);
                registry.keys.push_back(name);
            }
            else
            {
                Definition definition;
                definition.asset = name;
                if (!ParseNumber(value, definition.guid) || !AddDefinition(registry.characters, definition, error))
                    return Fail(error, "invalid reserved character: " + name + "; " + error);
            }
        }
        if (i == tokens.size())
            return Fail(error, "unterminated character persistence field");
        ++i;
    }
    if (i + 1 != tokens.size() || !hasVersion || (hasFlavors ? registry.keys.empty() : !hasCharacters))
        return Fail(error, "truncated or empty character persistence section");
    for (const Definition& definition : registry.characters)
        if (hasFlavors && std::find(registry.keys.begin(), registry.keys.end(), FlavorKey(definition.guid)) == registry.keys.end())
            return Fail(error, "registry character has no persistence entry: " + definition.asset);
    return true;
}

inline bool RegistrySection(const std::string& source, size_t& begin, size_t& end,
    size_t& rootEnd, std::string& error)
{
    std::vector<VdfToken> tokens;
    if (!VdfTokens(source, tokens, error)) return false;
    begin = end = rootEnd = std::string::npos;
    if (tokens.size() < 3 || tokens[0].control || !tokens[1].control || tokens[1].text != "{")
        return Fail(error, "mod VDF must have one root object");
    int depth = 0;
    for (size_t i = 1; i < tokens.size(); ++i)
    {
        const VdfToken& token = tokens[i];
        if (token.control)
        {
            depth += token.text == "{" ? 1 : -1;
            if (depth < 0) return Fail(error, "unbalanced mod VDF braces");
            if (!depth)
            {
                rootEnd = token.begin;
                if (i + 1 != tokens.size()) return Fail(error, "mod VDF must have one root object");
            }
            continue;
        }
        if (depth != 1) continue;
        if (!SameName(token.text, PERSISTENCE_KEY))
        {
            if (i + 1 < tokens.size() && !tokens[i + 1].control) ++i;
            continue;
        }
        if (begin != std::string::npos || i + 1 >= tokens.size() || !tokens[i + 1].control || tokens[i + 1].text != "{")
            return Fail(error, "character persistence must be one root-level section");
        begin = token.begin;
        int nested = 0;
        for (size_t j = i + 1; j < tokens.size(); ++j)
        {
            if (!tokens[j].control) continue;
            nested += tokens[j].text == "{" ? 1 : -1;
            if (!nested) { end = tokens[j].end; break; }
        }
        if (end == std::string::npos) return Fail(error, "unterminated character persistence section");
    }
    return (!depth && rootEnd != std::string::npos) || Fail(error, "unterminated mod VDF root");
}

inline bool ReadModRegistry(const std::string& source, Registry& registry, bool& found, std::string& error)
{
    size_t begin, end, rootEnd;
    found = false;
    if (!RegistrySection(source, begin, end, rootEnd, error)) return false;
    found = begin != std::string::npos;
    return !found || ReadRegistry(source.substr(begin, end - begin), registry, error);
}

inline bool RemoveModRegistry(const std::string& source, std::string& result, std::string& error)
{
    size_t begin, end, rootEnd;
    if (!RegistrySection(source, begin, end, rootEnd, error)) return false;
    result = source;
    if (begin == std::string::npos) return true;
    const size_t previousLine = source.rfind('\n', begin);
    const size_t lineStart = previousLine == std::string::npos ? 0 : previousLine + 1;
    if (source.substr(lineStart, begin - lineStart).find_first_not_of(" \t\r") == std::string::npos)
        begin = lineStart;
    size_t lineEnd = end;
    while (lineEnd < source.size() && (source[lineEnd] == ' ' || source[lineEnd] == '\t' || source[lineEnd] == '\r')) ++lineEnd;
    if (lineEnd < source.size() && source[lineEnd] == '\n') end = lineEnd + 1;
    result.erase(begin, end - begin);
    return true;
}

// Replace only generated metadata. Preserve comments, author fields, formatting
// and the requested bare CustomCharacters paths everywhere else in mod.vdf.
inline bool WriteModRegistryText(const std::string& source, std::string section,
    std::string& result, std::string& error)
{
    size_t begin, end, rootEnd;
    if (!RegistrySection(source, begin, end, rootEnd, error)) return false;
    const bool existing = begin != std::string::npos;
    const size_t position = existing ? begin : rootEnd;
    const size_t previousLine = source.rfind('\n', position);
    const size_t lineStart = previousLine == std::string::npos ? 0 : previousLine + 1;
    const std::string beforeToken = source.substr(lineStart, position - lineStart);
    const bool ownLine = beforeToken.find_first_not_of(" \t\r") == std::string::npos;
    const std::string indent = existing && ownLine ? beforeToken : "\t";
    const std::string newline = source.find("\r\n") != std::string::npos ? "\r\n" : "\n";
    section.pop_back(); // Keep the caller's existing trailing newline.
    for (size_t i = 0; (i = section.find('\n', i)) != std::string::npos;)
    {
        section.replace(i, 1, newline + indent);
        i += newline.size() + indent.size();
    }
    result = source;
    if (existing) result.replace(begin, end - begin, section);
    else result.insert(ownLine ? lineStart : rootEnd, (ownLine ? "" : newline) + indent + section + newline);
    return true;
}

inline std::string WriteCharacterMetadata(unsigned int version, std::vector<Definition> characters)
{
    std::sort(characters.begin(), characters.end(), [](const Definition& a, const Definition& b) {
        return a.asset < b.asset;
    });
    std::string text = std::string("\"") + PERSISTENCE_KEY + "\"\n{\n\t\"pdefVersion\" \"" +
        std::to_string(version) + "\"\n\t\"characters\"\n\t{\n";
    for (const Definition& definition : characters)
        text += "\t\t\"" + definition.asset + "\" \"" + std::to_string(definition.guid) + "\"\n";
    return text + "\t}\n}\n";
}

inline bool WriteModCharacterMetadata(const std::string& source, unsigned int version,
    const std::vector<Definition>& characters, std::string& result, std::string& error)
{
    if (characters.empty()) return RemoveModRegistry(source, result, error);
    return WriteModRegistryText(source, WriteCharacterMetadata(version, characters), result, error);
}

inline bool AppendInstalledPdef(const std::string& base, unsigned int version,
    std::vector<Definition> installed, Registry& registry, std::string& generated, std::string& error)
{
    error.clear();
    registry = Registry();
    size_t begin, end;
    if (!CharacterEnum(base, registry.keys, begin, end, error)) return false;
    registry.pdefVersion = version;
    std::sort(installed.begin(), installed.end(), [](const Definition& a, const Definition& b) {
        return a.guid < b.guid || (a.guid == b.guid && a.asset < b.asset);
    });
    std::string additions;
    const std::string newline = base.find("\r\n") != std::string::npos ? "\r\n" : "\n";
    for (const Definition& definition : installed)
    {
        if (!AddDefinition(registry.characters, definition, error)) return false;
        const std::string key = FlavorKey(definition.guid);
        if (std::find(registry.keys.begin(), registry.keys.end(), key) != registry.keys.end()) continue;
        registry.keys.push_back(key);
        additions += "\t" + key + newline;
    }
    generated = base;
    if (!additions.empty())
    {
        const size_t previousLine = base.rfind('\n', end);
        const size_t lineStart = previousLine == std::string::npos ? 0 : previousLine + 1;
        const size_t position = base.substr(lineStart, end - lineStart).find_first_not_of(" \t\r") == std::string::npos ? lineStart : end;
        if (position && base[position - 1] != '\n') additions.insert(0, newline);
        generated.insert(position, additions);
    }
    return true;
}
}
