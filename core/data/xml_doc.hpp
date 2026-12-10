#pragma once

#include <cstddef>
#include <cstdint>
#include <sstream>
#include <string>

#include <pugixml.hpp>

namespace sf2::data {

// Thin wrapper around pugixml: parses XML text (UTF-8, BOM-tolerant) into a
// document. Mirrors the game's `Wg.parse` (JS_MAP §7.2).
class xml_doc {
public:
    xml_doc() = default;

    // Parses XML from a string. Throws std::runtime_error on parse failure.
    void parse(const std::string& text);

    // Parses XML from raw bytes (treated as UTF-8 text).
    void parse(const std::uint8_t* data, std::size_t size);

    // Serializes the document back to XML text (the JS `Vk` printer). The
    // save system uses this to persist the users.xml document.
    void save(std::ostringstream& out, const char* indent, unsigned int flags,
              pugi::xml_encoding encoding) const {
        doc_.save(out, indent, flags, encoding);
    }

    pugi::xml_node root() const { return doc_.root(); }

private:
    pugi::xml_document doc_;
};

// Attribute helpers mirroring the game's `u` helpers (JS_MAP §7.2: ka/I/H).
bool xml_attr_bool(pugi::xml_node node, const char* name, bool def = false);
int xml_attr_int(pugi::xml_node node, const char* name, int def = 0);
float xml_attr_float(pugi::xml_node node, const char* name, float def = 0.0f);
double xml_attr_double(pugi::xml_node node, const char* name, double def = 0.0);

} // namespace sf2::data