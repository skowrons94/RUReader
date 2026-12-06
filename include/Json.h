#ifndef JSON_H_INCLUDED
#define JSON_H_INCLUDED

#include <string>
#include <utility>
#include <vector>

// A small JSON reader (RFC 8259), enough for the header line of a WebDAQ
// coincidence file. Every value remembers where it sits in the text, so that a
// part of the document (the time offsets, say) can be stored verbatim.
struct JsonValue {

  enum class Type { Null, Bool, Number, String, Array, Object };

  Type        type    = Type::Null;
  bool        boolean = false;
  double      number  = 0;
  std::string text;                                          // String: decoded UTF-8
  std::vector<JsonValue> items;                              // Array
  std::vector<std::pair<std::string,JsonValue>> members;     // Object, in file order
  size_t      begin = 0, end = 0;                            // [begin,end) in the source

  bool IsObject( ) const { return type == Type::Object; }
  bool IsArray ( ) const { return type == Type::Array;  }
  bool IsString( ) const { return type == Type::String; }
  bool IsNumber( ) const { return type == Type::Number; }

  // Member of an object, nullptr when absent or when this is not an object.
  const JsonValue* Get( const std::string& key ) const;

  // A string or a number as text ("3" for 3, "x" for "x"); empty otherwise.
  std::string AsText( ) const;
};

// Parses a whole document. On failure returns false and says why in error.
bool ParseJson( const std::string& source, JsonValue& value, std::string& error );

#endif // JSON_H_INCLUDED
