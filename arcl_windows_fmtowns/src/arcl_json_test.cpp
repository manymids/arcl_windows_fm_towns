#include <cstdlib>
#include <iostream>

#include "arcl_json.h"

namespace
{
void Check(bool condition,const char message[])
{
	if(!condition)
	{
		std::cerr << "FAILED: " << message << std::endl;
		std::exit(1);
	}
}

bool Fails(const char json[])
{
	ArclJson::Value value;
	return !ArclJson::Parse(json,value);
}
}

int main(void)
{
	ArclJson::Value value;
	Check(ArclJson::Parse(R"( {"a":[1,-2.5e-1,true,false,null,"x\"y\\z\/\n\u00e9\ud83d\ude00"],"b":{},"a2":[] } )",value),"a valid document must parse.");
	Check(value.IsObject() && 3==value.members.size(),"members must be kept in order.");
	const auto *a=value.Find("a");
	Check(nullptr!=a && a->IsArray() && 6==a->items.size(),"arrays must parse.");
	int64_t i=0;
	Check(a->items[0].GetInt64(i) && 1==i,"integers must be exact.");
	Check(!a->items[1].IsInteger() && -0.25==a->items[1].number,"fractions and exponents must parse.");
	Check(a->items[2].IsBool() && a->items[2].boolean && a->items[3].IsBool() && !a->items[3].boolean && a->items[4].IsNull(),"literals must parse.");
	Check("x\"y\\z/\n\xC3\xA9\xF0\x9F\x98\x80"==a->items[5].text,"escapes and surrogate pairs must decode to UTF-8.");
	Check(ArclJson::Parse("60.0",value) && value.GetInt64(i) && 60==i,"an integral number written with a fraction is an integer.");
	Check(ArclJson::Parse("4294967295",value) && value.GetInt64(i) && 4294967295LL==i,"large integers must be exact.");
	uint64_t u=0;
	Check(ArclJson::Parse("-1",value) && !value.GetUint64(u),"negative numbers are not unsigned.");
	Check(ArclJson::Parse(R"({"k":1,"k":2})",value) && value.Find("k")->GetInt64(i) && 2==i,"the last duplicate key wins.");

	Check(Fails(""),"empty input is an error.");
	Check(Fails("{"),"truncated object is an error.");
	Check(Fails("{\"a\":1,}"),"trailing comma is an error.");
	Check(Fails("[1 2]"),"missing comma is an error.");
	Check(Fails("{\"a\":01}"),"leading zero is an error.");
	Check(Fails("\"a\tb\""),"raw control character in a string is an error.");
	Check(Fails("\"\\x\""),"unknown escape is an error.");
	Check(Fails("{} x"),"data after the value is an error.");
	Check(Fails("tru"),"bad literal is an error.");
	std::string deep(100,'[');
	deep+=std::string(100,']');
	Check(Fails(deep.c_str()),"nesting is bounded.");

	Check("a\\u001bb\\u0000c\\\"\\\\\\n"==ArclJson::Escape(std::string("a\x1b" "b\0c\"\\\n",8)),"control characters must be escaped.");
	Check("\xEF\xBF\xBD"==ArclJson::Escape("\xFF"),"invalid UTF-8 must be replaced.");
	Check("\xE3\x81\x82"==ArclJson::Escape("\xE3\x81\x82"),"valid UTF-8 must pass through.");
	Check(ArclJson::Parse(R"({"id":12345678901234567890,"s":"\u0001"})",value) && R"({"id":12345678901234567890,"s":"\u0001"})"==ArclJson::Dump(value),"Dump must round-trip numbers by their source text.");
	return 0;
}
