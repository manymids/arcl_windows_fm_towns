#ifndef ARCL_JSON_IS_INCLUDED
#define ARCL_JSON_IS_INCLUDED

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

/*! Small, dependency-free JSON reader and writer for the ARCL MCP layer.

    It reads one complete RFC 8259 JSON text (objects, arrays, strings with
    all escapes including surrogate pairs, numbers, true/false/null) and keeps
    object members in document order.  Numbers keep their source text so a
    request id is echoed exactly as the client sent it.

    Escape() always produces valid JSON string contents: control characters
    are written as \uXXXX (or their short forms) and invalid UTF-8 bytes are
    replaced by U+FFFD, so guest console bytes can never break a reply.
*/
namespace ArclJson
{
class Value
{
public:
	enum Type
	{
		NUL,
		BOOLEAN,
		NUMBER,
		STRING,
		ARRAY,
		OBJECT,
	};

	Type type=NUL;
	bool boolean=false;
	double number=0.0;
	std::string text;   // STRING: decoded UTF-8.  NUMBER: the source text.
	std::vector <Value> items;   // ARRAY
	std::vector <std::pair <std::string,Value> > members;   // OBJECT, in document order

	bool IsNull(void) const { return NUL==type; }
	bool IsBool(void) const { return BOOLEAN==type; }
	bool IsNumber(void) const { return NUMBER==type; }
	bool IsString(void) const { return STRING==type; }
	bool IsArray(void) const { return ARRAY==type; }
	bool IsObject(void) const { return OBJECT==type; }

	/*! Object member lookup.  Returns nullptr when this is not an object or
	    the key is absent.  When a key is repeated, the last one wins. */
	const Value *Find(const std::string &key) const;
	bool Has(const std::string &key) const { return nullptr!=Find(key); }

	/*! True when this is a number with no fraction that fits the type. */
	bool GetInt64(int64_t &value) const;
	bool GetUint64(uint64_t &value) const;
	bool IsInteger(void) const;

	static Value MakeObject(void);
	static Value MakeString(const std::string &text);
};

/*! Parse one JSON text.  Leading/trailing whitespace is allowed, anything
    else after the value is an error.  Nesting is limited to 64 levels. */
bool Parse(const std::string &json,Value &value,std::string *error=nullptr);

/*! Serialize a value (compact, one line). */
std::string Dump(const Value &value);

/*! Escape a UTF-8 string for use between JSON double quotes. */
std::string Escape(const std::string &text);

/*! Escape() with the surrounding double quotes. */
std::string Quote(const std::string &text);
}

#endif
