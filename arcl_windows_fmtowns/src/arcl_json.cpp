#include <cerrno>
#include <cmath>
#include <cstdlib>
#include <limits>

#include "arcl_json.h"

namespace ArclJson
{
const Value *Value::Find(const std::string &key) const
{
	if(OBJECT!=type) return nullptr;
	for(auto i=members.size(); 0<i; --i)
	{
		if(members[i-1].first==key) return &members[i-1].second;
	}
	return nullptr;
}

bool Value::IsInteger(void) const
{
	return NUMBER==type && std::isfinite(number) && std::floor(number)==number;
}

bool Value::GetInt64(int64_t &value) const
{
	if(!IsInteger()) return false;
	// Integral values without an exponent or fraction are read exactly from
	// the source text; others (e.g. 1e3, 60.0) go through the double.
	if(text.find_first_of(".eE")==std::string::npos)
	{
		errno=0;
		char *end=nullptr;
		const auto parsed=std::strtoll(text.c_str(),&end,10);
		if(0!=errno || '\0'!=*end) return false;
		value=parsed;
		return true;
	}
	if(number<-9223372036854775808.0 || 9223372036854775807.0<=number) return false;
	value=static_cast<int64_t>(number);
	return true;
}

bool Value::GetUint64(uint64_t &value) const
{
	if(!IsInteger() || number<0) return false;
	if(text.find_first_of(".eE")==std::string::npos)
	{
		if(!text.empty() && '-'==text[0])
		{
			value=0;   // "-0"
			return true;
		}
		errno=0;
		char *end=nullptr;
		const auto parsed=std::strtoull(text.c_str(),&end,10);
		if(0!=errno || '\0'!=*end) return false;
		value=parsed;
		return true;
	}
	if(18446744073709551616.0<=number) return false;
	value=static_cast<uint64_t>(number);
	return true;
}

Value Value::MakeObject(void)
{
	Value value;
	value.type=OBJECT;
	return value;
}

Value Value::MakeString(const std::string &text)
{
	Value value;
	value.type=STRING;
	value.text=text;
	return value;
}

namespace
{
class Parser
{
public:
	Parser(const std::string &json) : json(json)
	{
	}

	bool Run(Value &value,std::string &error)
	{
		SkipSpace();
		if(!ParseValue(value,0))
		{
			error=message+" at offset "+std::to_string(pos);
			return false;
		}
		SkipSpace();
		if(pos!=json.size())
		{
			error="unexpected data after the JSON value at offset "+std::to_string(pos);
			return false;
		}
		return true;
	}

private:
	static constexpr int MAX_DEPTH=64;
	const std::string &json;
	size_t pos=0;
	std::string message;

	bool Fail(const char text[])
	{
		message=text;
		return false;
	}

	void SkipSpace(void)
	{
		while(pos<json.size() && (' '==json[pos] || '\t'==json[pos] || '\n'==json[pos] || '\r'==json[pos])) ++pos;
	}

	bool Literal(const char word[])
	{
		size_t n=0;
		while('\0'!=word[n]) ++n;
		if(0!=json.compare(pos,n,word)) return Fail("invalid literal");
		pos+=n;
		return true;
	}

	bool ParseValue(Value &value,int depth)
	{
		if(MAX_DEPTH<depth) return Fail("nesting too deep");
		if(pos>=json.size()) return Fail("unexpected end of input");
		switch(json[pos])
		{
		case '{': return ParseObject(value,depth);
		case '[': return ParseArray(value,depth);
		case '"':
			value.type=Value::STRING;
			return ParseString(value.text);
		case 't':
			value.type=Value::BOOLEAN;
			value.boolean=true;
			return Literal("true");
		case 'f':
			value.type=Value::BOOLEAN;
			value.boolean=false;
			return Literal("false");
		case 'n':
			value.type=Value::NUL;
			return Literal("null");
		default:
			return ParseNumber(value);
		}
	}

	bool ParseObject(Value &value,int depth)
	{
		value.type=Value::OBJECT;
		++pos;
		SkipSpace();
		if(pos<json.size() && '}'==json[pos])
		{
			++pos;
			return true;
		}
		for(;;)
		{
			SkipSpace();
			if(pos>=json.size() || '"'!=json[pos]) return Fail("expected a member name");
			std::string key;
			if(!ParseString(key)) return false;
			SkipSpace();
			if(pos>=json.size() || ':'!=json[pos]) return Fail("expected ':'");
			++pos;
			SkipSpace();
			value.members.emplace_back(std::move(key),Value());
			if(!ParseValue(value.members.back().second,depth+1)) return false;
			SkipSpace();
			if(pos>=json.size()) return Fail("unexpected end of input in an object");
			if(','==json[pos])
			{
				++pos;
				continue;
			}
			if('}'==json[pos])
			{
				++pos;
				return true;
			}
			return Fail("expected ',' or '}'");
		}
	}

	bool ParseArray(Value &value,int depth)
	{
		value.type=Value::ARRAY;
		++pos;
		SkipSpace();
		if(pos<json.size() && ']'==json[pos])
		{
			++pos;
			return true;
		}
		for(;;)
		{
			SkipSpace();
			value.items.emplace_back();
			if(!ParseValue(value.items.back(),depth+1)) return false;
			SkipSpace();
			if(pos>=json.size()) return Fail("unexpected end of input in an array");
			if(','==json[pos])
			{
				++pos;
				continue;
			}
			if(']'==json[pos])
			{
				++pos;
				return true;
			}
			return Fail("expected ',' or ']'");
		}
	}

	static void AppendUtf8(std::string &out,uint32_t cp)
	{
		if(cp<0x80)
		{
			out+=static_cast<char>(cp);
		}
		else if(cp<0x800)
		{
			out+=static_cast<char>(0xC0|(cp>>6));
			out+=static_cast<char>(0x80|(cp&0x3F));
		}
		else if(cp<0x10000)
		{
			out+=static_cast<char>(0xE0|(cp>>12));
			out+=static_cast<char>(0x80|((cp>>6)&0x3F));
			out+=static_cast<char>(0x80|(cp&0x3F));
		}
		else
		{
			out+=static_cast<char>(0xF0|(cp>>18));
			out+=static_cast<char>(0x80|((cp>>12)&0x3F));
			out+=static_cast<char>(0x80|((cp>>6)&0x3F));
			out+=static_cast<char>(0x80|(cp&0x3F));
		}
	}

	bool Hex4(uint32_t &cp)
	{
		if(pos+4>json.size()) return Fail("truncated \\u escape");
		cp=0;
		for(int i=0; i<4; ++i)
		{
			const auto c=json[pos++];
			cp<<=4;
			if('0'<=c && c<='9') cp|=static_cast<uint32_t>(c-'0');
			else if('a'<=c && c<='f') cp|=static_cast<uint32_t>(c-'a'+10);
			else if('A'<=c && c<='F') cp|=static_cast<uint32_t>(c-'A'+10);
			else return Fail("invalid \\u escape");
		}
		return true;
	}

	bool ParseString(std::string &out)
	{
		++pos;   // opening quote
		out.clear();
		while(pos<json.size())
		{
			const auto c=static_cast<unsigned char>(json[pos]);
			if('"'==c)
			{
				++pos;
				return true;
			}
			if(c<0x20) return Fail("unescaped control character in a string");
			if('\\'!=c)
			{
				out+=static_cast<char>(c);
				++pos;
				continue;
			}
			if(++pos>=json.size()) return Fail("truncated escape");
			const auto e=json[pos++];
			switch(e)
			{
			case '"': out+='"'; break;
			case '\\': out+='\\'; break;
			case '/': out+='/'; break;
			case 'b': out+='\b'; break;
			case 'f': out+='\f'; break;
			case 'n': out+='\n'; break;
			case 'r': out+='\r'; break;
			case 't': out+='\t'; break;
			case 'u':
				{
					uint32_t cp=0;
					if(!Hex4(cp)) return false;
					if(0xD800<=cp && cp<=0xDBFF)
					{
						uint32_t low=0;
						const auto save=pos;
						if(pos+1<json.size() && '\\'==json[pos] && 'u'==json[pos+1])
						{
							pos+=2;
							if(!Hex4(low)) return false;
							if(0xDC00<=low && low<=0xDFFF)
							{
								cp=0x10000+((cp-0xD800)<<10)+(low-0xDC00);
							}
							else
							{
								pos=save;
								cp=0xFFFD;
							}
						}
						else
						{
							cp=0xFFFD;
						}
					}
					else if(0xDC00<=cp && cp<=0xDFFF)
					{
						cp=0xFFFD;
					}
					AppendUtf8(out,cp);
				}
				break;
			default:
				return Fail("invalid escape");
			}
		}
		return Fail("unterminated string");
	}

	bool ParseNumber(Value &value)
	{
		const auto begin=pos;
		auto Digit=[&](size_t p) { return p<json.size() && '0'<=json[p] && json[p]<='9'; };
		if(pos<json.size() && '-'==json[pos]) ++pos;
		if(!Digit(pos)) return Fail("invalid value");
		if('0'==json[pos])
		{
			++pos;
		}
		else
		{
			while(Digit(pos)) ++pos;
		}
		if(pos<json.size() && '.'==json[pos])
		{
			++pos;
			if(!Digit(pos)) return Fail("invalid number");
			while(Digit(pos)) ++pos;
		}
		if(pos<json.size() && ('e'==json[pos] || 'E'==json[pos]))
		{
			++pos;
			if(pos<json.size() && ('+'==json[pos] || '-'==json[pos])) ++pos;
			if(!Digit(pos)) return Fail("invalid number");
			while(Digit(pos)) ++pos;
		}
		value.type=Value::NUMBER;
		value.text=json.substr(begin,pos-begin);
		value.number=std::strtod(value.text.c_str(),nullptr);
		return true;
	}
};

void DumpTo(std::string &out,const Value &value)
{
	switch(value.type)
	{
	case Value::NUL: out+="null"; break;
	case Value::BOOLEAN: out+=(value.boolean ? "true" : "false"); break;
	case Value::NUMBER: out+=(value.text.empty() ? std::string("0") : value.text); break;
	case Value::STRING: out+=Quote(value.text); break;
	case Value::ARRAY:
		out+='[';
		for(size_t i=0; i<value.items.size(); ++i)
		{
			if(0<i) out+=',';
			DumpTo(out,value.items[i]);
		}
		out+=']';
		break;
	case Value::OBJECT:
		out+='{';
		for(size_t i=0; i<value.members.size(); ++i)
		{
			if(0<i) out+=',';
			out+=Quote(value.members[i].first);
			out+=':';
			DumpTo(out,value.members[i].second);
		}
		out+='}';
		break;
	}
}

// Length of a valid UTF-8 sequence starting at p, or 0 when invalid.
size_t Utf8Length(const std::string &s,size_t p)
{
	const auto c=static_cast<unsigned char>(s[p]);
	size_t n=0;
	uint32_t cp=0,min=0;
	if(c<0x80) return 1;
	else if(0xC2<=c && c<=0xDF) { n=2; cp=c&0x1F; min=0x80; }
	else if(0xE0<=c && c<=0xEF) { n=3; cp=c&0x0F; min=0x800; }
	else if(0xF0<=c && c<=0xF4) { n=4; cp=c&0x07; min=0x10000; }
	else return 0;
	if(p+n>s.size()) return 0;
	for(size_t i=1; i<n; ++i)
	{
		const auto d=static_cast<unsigned char>(s[p+i]);
		if(0x80!=(d&0xC0)) return 0;
		cp=(cp<<6)|(d&0x3F);
	}
	if(cp<min || 0x10FFFF<cp || (0xD800<=cp && cp<=0xDFFF)) return 0;
	return n;
}
}

bool Parse(const std::string &json,Value &value,std::string *error)
{
	value=Value();
	std::string message;
	Parser parser(json);
	if(parser.Run(value,message)) return true;
	if(nullptr!=error) *error=message;
	value=Value();
	return false;
}

std::string Dump(const Value &value)
{
	std::string out;
	DumpTo(out,value);
	return out;
}

std::string Escape(const std::string &text)
{
	static const char hex[]="0123456789abcdef";
	std::string out;
	out.reserve(text.size()+8);
	for(size_t p=0; p<text.size(); )
	{
		const auto c=static_cast<unsigned char>(text[p]);
		if(c<0x80)
		{
			switch(c)
			{
			case '"': out+="\\\""; break;
			case '\\': out+="\\\\"; break;
			case '\b': out+="\\b"; break;
			case '\f': out+="\\f"; break;
			case '\n': out+="\\n"; break;
			case '\r': out+="\\r"; break;
			case '\t': out+="\\t"; break;
			default:
				if(c<0x20 || 0x7F==c)
				{
					out+="\\u00";
					out+=hex[c>>4];
					out+=hex[c&15];
				}
				else
				{
					out+=static_cast<char>(c);
				}
				break;
			}
			++p;
			continue;
		}
		const auto n=Utf8Length(text,p);
		if(0==n)
		{
			out+="\xEF\xBF\xBD";   // U+FFFD for a byte that is not valid UTF-8
			++p;
		}
		else
		{
			out.append(text,p,n);
			p+=n;
		}
	}
	return out;
}

std::string Quote(const std::string &text)
{
	return "\""+Escape(text)+"\"";
}
}
