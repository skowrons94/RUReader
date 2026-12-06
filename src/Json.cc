#include <cmath>
#include <cstdlib>
#include <sstream>

#include "Json.h"

namespace {

  const int kMaxDepth = 256;

  class Parser {

  public:

    explicit Parser( const std::string& s ) : fS( s ) {}

    bool Document( JsonValue& v )
    {
      SkipSpace( );
      if( !Value( v, 0 ) ) return false;
      SkipSpace( );
      if( fPos != fS.size( ) ) return Fail( "unexpected text after the document" );
      return true;
    }

    std::string Error( ) const
    {
      std::ostringstream out;
      out << fError << " at offset " << fPos;
      return out.str( );
    }

  private:

    const std::string& fS;
    size_t             fPos = 0;
    std::string        fError;

    bool Fail( const char* why ){ if( fError.empty( ) ) fError = why; return false; }

    void SkipSpace( )
    {
      while( fPos < fS.size( ) &&
             ( fS[fPos] == ' ' || fS[fPos] == '\t' || fS[fPos] == '\n' || fS[fPos] == '\r' ) )
        ++fPos;
    }

    bool Literal( const char* word )
    {
      for( const char* c = word; *c; ++c, ++fPos )
        if( fPos >= fS.size( ) || fS[fPos] != *c ) return Fail( "invalid literal" );
      return true;
    }

    bool Value( JsonValue& v, int depth )
    {
      if( depth > kMaxDepth ) return Fail( "nesting too deep" );
      if( fPos >= fS.size( ) ) return Fail( "unexpected end of text" );

      v = JsonValue( );
      v.begin = fPos;
      bool ok = false;

      switch( fS[fPos] ){
        case '{': ok = Object( v, depth ); break;
        case '[': ok = Array( v, depth );  break;
        case '"': v.type = JsonValue::Type::String; ok = String( v.text ); break;
        case 't': v.type = JsonValue::Type::Bool; v.boolean = true;  ok = Literal( "true" );  break;
        case 'f': v.type = JsonValue::Type::Bool; v.boolean = false; ok = Literal( "false" ); break;
        case 'n': v.type = JsonValue::Type::Null; ok = Literal( "null" ); break;
        default:  v.type = JsonValue::Type::Number; ok = Number( v.number ); break;
      }

      v.end = fPos;
      return ok;
    }

    bool Object( JsonValue& v, int depth )
    {
      v.type = JsonValue::Type::Object;
      ++fPos;                                     // '{'
      SkipSpace( );
      if( fPos < fS.size( ) && fS[fPos] == '}' ){ ++fPos; return true; }

      while( true ){
        SkipSpace( );
        if( fPos >= fS.size( ) || fS[fPos] != '"' ) return Fail( "expected a member name" );
        std::string key;
        if( !String( key ) ) return false;
        SkipSpace( );
        if( fPos >= fS.size( ) || fS[fPos] != ':' ) return Fail( "expected ':'" );
        ++fPos;
        SkipSpace( );
        v.members.emplace_back( key, JsonValue( ) );
        if( !Value( v.members.back( ).second, depth + 1 ) ) return false;
        SkipSpace( );
        if( fPos >= fS.size( ) ) return Fail( "unterminated object" );
        if( fS[fPos] == ',' ){ ++fPos; continue; }
        if( fS[fPos] == '}' ){ ++fPos; return true; }
        return Fail( "expected ',' or '}'" );
      }
    }

    bool Array( JsonValue& v, int depth )
    {
      v.type = JsonValue::Type::Array;
      ++fPos;                                     // '['
      SkipSpace( );
      if( fPos < fS.size( ) && fS[fPos] == ']' ){ ++fPos; return true; }

      while( true ){
        SkipSpace( );
        v.items.emplace_back( );
        if( !Value( v.items.back( ), depth + 1 ) ) return false;
        SkipSpace( );
        if( fPos >= fS.size( ) ) return Fail( "unterminated array" );
        if( fS[fPos] == ',' ){ ++fPos; continue; }
        if( fS[fPos] == ']' ){ ++fPos; return true; }
        return Fail( "expected ',' or ']'" );
      }
    }

    static void AppendUtf8( std::string& out, unsigned long cp )
    {
      if( cp < 0x80 ) out += static_cast<char>( cp );
      else if( cp < 0x800 ){
        out += static_cast<char>( 0xC0 | ( cp >> 6 ) );
        out += static_cast<char>( 0x80 | ( cp & 0x3F ) );
      }
      else if( cp < 0x10000 ){
        out += static_cast<char>( 0xE0 | ( cp >> 12 ) );
        out += static_cast<char>( 0x80 | ( ( cp >> 6 ) & 0x3F ) );
        out += static_cast<char>( 0x80 | ( cp & 0x3F ) );
      }
      else{
        out += static_cast<char>( 0xF0 | ( cp >> 18 ) );
        out += static_cast<char>( 0x80 | ( ( cp >> 12 ) & 0x3F ) );
        out += static_cast<char>( 0x80 | ( ( cp >> 6 ) & 0x3F ) );
        out += static_cast<char>( 0x80 | ( cp & 0x3F ) );
      }
    }

    bool Hex4( unsigned long& cp )
    {
      if( fPos + 4 > fS.size( ) ) return Fail( "truncated \\u escape" );
      cp = 0;
      for( int k = 0; k < 4; ++k ){
        const char c = fS[fPos++];
        cp <<= 4;
        if     ( c >= '0' && c <= '9' ) cp |= static_cast<unsigned long>( c - '0' );
        else if( c >= 'a' && c <= 'f' ) cp |= static_cast<unsigned long>( c - 'a' + 10 );
        else if( c >= 'A' && c <= 'F' ) cp |= static_cast<unsigned long>( c - 'A' + 10 );
        else return Fail( "invalid \\u escape" );
      }
      return true;
    }

    bool String( std::string& out )
    {
      ++fPos;                                     // opening quote
      out.clear( );
      while( fPos < fS.size( ) ){
        const char c = fS[fPos++];
        if( c == '"' ) return true;
        if( static_cast<unsigned char>( c ) < 0x20 ) return Fail( "control character in a string" );
        if( c != '\\' ){ out += c; continue; }
        if( fPos >= fS.size( ) ) break;
        const char e = fS[fPos++];
        switch( e ){
          case '"':  out += '"';  break;
          case '\\': out += '\\'; break;
          case '/':  out += '/';  break;
          case 'b':  out += '\b'; break;
          case 'f':  out += '\f'; break;
          case 'n':  out += '\n'; break;
          case 'r':  out += '\r'; break;
          case 't':  out += '\t'; break;
          case 'u': {
            unsigned long cp = 0;
            if( !Hex4( cp ) ) return false;
            // A surrogate pair; a lone half becomes U+FFFD, as Python writes it.
            if( cp >= 0xD800 && cp <= 0xDBFF && fPos + 1 < fS.size( ) &&
                fS[fPos] == '\\' && fS[fPos+1] == 'u' ){
              const size_t keep = fPos;
              fPos += 2;
              unsigned long low = 0;
              if( !Hex4( low ) ) return false;
              if( low >= 0xDC00 && low <= 0xDFFF ) cp = 0x10000 + ( ( cp - 0xD800 ) << 10 ) + ( low - 0xDC00 );
              else{ fPos = keep; cp = 0xFFFD; }
            }
            else if( cp >= 0xD800 && cp <= 0xDFFF ) cp = 0xFFFD;
            AppendUtf8( out, cp );
            break;
          }
          default: return Fail( "invalid escape" );
        }
      }
      return Fail( "unterminated string" );
    }

    bool Number( double& value )
    {
      const size_t start = fPos;
      if( fPos < fS.size( ) && fS[fPos] == '-' ) ++fPos;
      // Python's json module writes NaN, Infinity and -Infinity, which are not
      // JSON but do appear in its output (a calibration, a gate setting).
      if( fS.compare( fPos, 3, "NaN" ) == 0 && fPos == start ){
        fPos += 3; value = std::nan( "" ); return true;
      }
      if( fS.compare( fPos, 8, "Infinity" ) == 0 ){
        value = ( fPos > start ) ? -HUGE_VAL : HUGE_VAL; fPos += 8; return true;
      }
      auto digits = [this]( ){
        const size_t from = fPos;
        while( fPos < fS.size( ) && fS[fPos] >= '0' && fS[fPos] <= '9' ) ++fPos;
        return fPos - from;
      };
      if( digits( ) == 0 ) return Fail( "invalid value" );
      if( fPos < fS.size( ) && fS[fPos] == '.' ){ ++fPos; if( digits( ) == 0 ) return Fail( "invalid number" ); }
      if( fPos < fS.size( ) && ( fS[fPos] == 'e' || fS[fPos] == 'E' ) ){
        ++fPos;
        if( fPos < fS.size( ) && ( fS[fPos] == '+' || fS[fPos] == '-' ) ) ++fPos;
        if( digits( ) == 0 ) return Fail( "invalid number" );
      }
      const std::string token = fS.substr( start, fPos - start );
      value = std::strtod( token.c_str( ), nullptr );
      return true;
    }
  };

}

const JsonValue* JsonValue::Get( const std::string& key ) const
{
  if( type != Type::Object ) return nullptr;
  for( const auto& m : members )
    if( m.first == key ) return &m.second;
  return nullptr;
}

std::string JsonValue::AsText( ) const
{
  if( type == Type::String ) return text;
  if( type == Type::Number ){
    std::ostringstream out;
    if( std::floor( number ) == number && std::fabs( number ) < 9.0e15 )
      out << static_cast<long long>( number );
    else
      out << number;
    return out.str( );
  }
  return "";
}

bool ParseJson( const std::string& source, JsonValue& value, std::string& error )
{
  Parser parser( source );
  if( parser.Document( value ) ) return true;
  error = parser.Error( );
  return false;
}
