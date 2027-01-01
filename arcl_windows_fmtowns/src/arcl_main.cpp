/*
  Phase-0 executable for the ARCL host.

  This is intentionally a finite, deterministic runner rather than an MCP
  server.  The command server will become the sole public owner of this loop in
  Phase 1.
*/
#include <algorithm>
#include <cstdlib>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <deque>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <mutex>
#include <memory>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#include <io.h>
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#ifdef OUT
#undef OUT
#endif
#ifdef interface
#undef interface
#endif
#else
#include <unistd.h>
#endif

#include "arcl_capture_host.h"
#include "arcl_json.h"
#include "arcl_mcp_server.h"
#include "arcl_vm_runner.h"
#include "arcl_window.h"
#include "i486debugmemaccess.h"
#include "i486symtable.h"
#include "townsargv.h"
#include "yspngenc.h"

namespace
{
struct OutsideWorldSoundDeleter
{
	Outside_World *outsideWorld=nullptr;
	void operator()(Outside_World::Sound *sound) const
	{
		if(nullptr!=outsideWorld && nullptr!=sound) outsideWorld->DeleteSound(sound);
	}
};

struct OutsideWorldWindowDeleter
{
	Outside_World *outsideWorld=nullptr;
	void operator()(Outside_World::WindowInterface *window) const
	{
		if(nullptr!=outsideWorld && nullptr!=window) outsideWorld->DeleteWindowInterface(window);
	}
};

std::string Base64(const unsigned char data[],size_t length)
{
	static const char alphabet[]="ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
	std::string encoded;
	encoded.reserve((length+2)/3*4);
	for(size_t i=0; i<length; i+=3)
	{
		const auto value=(unsigned(data[i])<<16)|((i+1<length ? unsigned(data[i+1]) : 0)<<8)|(i+2<length ? unsigned(data[i+2]) : 0);
		encoded+=alphabet[(value>>18)&63]; encoded+=alphabet[(value>>12)&63];
		encoded+=(i+1<length ? alphabet[(value>>6)&63] : '=');
		encoded+=(i+2<length ? alphabet[value&63] : '=');
	}
	return encoded;
}

using ArclJson::Value;

std::string JsonEscape(const std::string &text)
{
	return ArclJson::Escape(text);
}

// Argument access.  tools/call arguments were already checked against the
// tool's inputSchema by ArclMcpServer, so declared arguments have the declared
// type; these helpers still check, because macro steps and deprecated aliases
// reach the handlers too.
bool HasArg(const Value &args,const char key[])
{
	const auto *value=args.Find(key);
	return nullptr!=value && !value->IsNull();
}
std::string ArgString(const Value &args,const char key[],const std::string &defaultValue="")
{
	const auto *value=args.Find(key);
	return (nullptr!=value && value->IsString() ? value->text : defaultValue);
}
bool ArgBool(const Value &args,const char key[],bool defaultValue=false)
{
	const auto *value=args.Find(key);
	return (nullptr!=value && value->IsBool() ? value->boolean : defaultValue);
}
enum ArgStatus
{
	ARG_ABSENT,
	ARG_OK,
	ARG_BAD,
};
ArgStatus ArgUnsigned(const Value &args,const char key[],uint64_t &result)
{
	if(!HasArg(args,key)) return ARG_ABSENT;
	return (args.Find(key)->GetUint64(result) ? ARG_OK : ARG_BAD);
}
ArgStatus ArgInteger(const Value &args,const char key[],int64_t &result)
{
	if(!HasArg(args,key)) return ARG_ABSENT;
	return (args.Find(key)->GetInt64(result) ? ARG_OK : ARG_BAD);
}
/*! ARCL 0.6 12.4: a hex string needs a 0x/0X or $ prefix or an h/H suffix.
    A string with none of them is rejected, never read as decimal or octal. */
bool ParseHexNumber(const std::string &text,uint64_t &result)
{
	std::string digits;
	if(2<text.size() && '0'==text[0] && ('x'==text[1] || 'X'==text[1])) digits=text.substr(2);
	else if(1<text.size() && '$'==text[0]) digits=text.substr(1);
	else if(1<text.size() && ('h'==text.back() || 'H'==text.back())) digits=text.substr(0,text.size()-1);
	else return false;
	if(digits.empty() || 16<digits.size()) return false;
	uint64_t value=0;
	for(auto c : digits)
	{
		value<<=4;
		if('0'<=c && c<='9') value|=static_cast<uint64_t>(c-'0');
		else if('a'<=c && c<='f') value|=static_cast<uint64_t>(c-'a'+10);
		else if('A'<=c && c<='F') value|=static_cast<uint64_t>(c-'A'+10);
		else return false;
	}
	result=value;
	return true;
}
ArgStatus ArgAddress(const Value &args,const char key[],uint64_t &result)
{
	if(!HasArg(args,key)) return ARG_ABSENT;
	const auto &value=*args.Find(key);
	if(value.IsString()) return (ParseHexNumber(value.text,result) ? ARG_OK : ARG_BAD);
	return (value.GetUint64(result) ? ARG_OK : ARG_BAD);
}
/*! "0x" + lower-case hex, zero-padded to digits. */
std::string Hex(uint64_t value,unsigned int digits=8)
{
	static const char hex[]="0123456789abcdef";
	std::string text;
	do
	{
		text.insert(text.begin(),hex[value&15]);
		value>>=4;
	} while(0!=value || text.size()<digits);
	return "0x"+text;
}
std::string Lower(std::string text)
{
	for(auto &c : text) c=static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
	return text;
}
std::string Upper(std::string text)
{
	for(auto &c : text) c=static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
	return text;
}

/*! ARCL 0.6 12.6 key names: canonical lower-case name -> TOWNS JIS key.
    The first entry for a key code is its canonical (reply) name; later
    entries for the same code are aliases. */
struct KeyName
{
	const char *name;
	unsigned int code;
};
const KeyName KEY_NAMES[]=
{
	{"a",TOWNS_JISKEY_A},{"b",TOWNS_JISKEY_B},{"c",TOWNS_JISKEY_C},{"d",TOWNS_JISKEY_D},{"e",TOWNS_JISKEY_E},
	{"f",TOWNS_JISKEY_F},{"g",TOWNS_JISKEY_G},{"h",TOWNS_JISKEY_H},{"i",TOWNS_JISKEY_I},{"j",TOWNS_JISKEY_J},
	{"k",TOWNS_JISKEY_K},{"l",TOWNS_JISKEY_L},{"m",TOWNS_JISKEY_M},{"n",TOWNS_JISKEY_N},{"o",TOWNS_JISKEY_O},
	{"p",TOWNS_JISKEY_P},{"q",TOWNS_JISKEY_Q},{"r",TOWNS_JISKEY_R},{"s",TOWNS_JISKEY_S},{"t",TOWNS_JISKEY_T},
	{"u",TOWNS_JISKEY_U},{"v",TOWNS_JISKEY_V},{"w",TOWNS_JISKEY_W},{"x",TOWNS_JISKEY_X},{"y",TOWNS_JISKEY_Y},
	{"z",TOWNS_JISKEY_Z},
	{"0",TOWNS_JISKEY_0},{"1",TOWNS_JISKEY_1},{"2",TOWNS_JISKEY_2},{"3",TOWNS_JISKEY_3},{"4",TOWNS_JISKEY_4},
	{"5",TOWNS_JISKEY_5},{"6",TOWNS_JISKEY_6},{"7",TOWNS_JISKEY_7},{"8",TOWNS_JISKEY_8},{"9",TOWNS_JISKEY_9},
	{"return",TOWNS_JISKEY_RETURN},{"enter",TOWNS_JISKEY_RETURN},
	{"space",TOWNS_JISKEY_SPACE},
	{"escape",TOWNS_JISKEY_ESC},{"esc",TOWNS_JISKEY_ESC},
	{"backspace",TOWNS_JISKEY_BACKSPACE},{"bs",TOWNS_JISKEY_BACKSPACE},
	{"tab",TOWNS_JISKEY_TAB},
	{"shift",TOWNS_JISKEY_SHIFT},
	{"ctrl",TOWNS_JISKEY_CTRL},
	{"up",TOWNS_JISKEY_UP},{"down",TOWNS_JISKEY_DOWN},{"left",TOWNS_JISKEY_LEFT},{"right",TOWNS_JISKEY_RIGHT},
	{"home",TOWNS_JISKEY_HOME},
	{"insert",TOWNS_JISKEY_INSERT},{"ins",TOWNS_JISKEY_INSERT},
	{"delete",TOWNS_JISKEY_DELETE},{"del",TOWNS_JISKEY_DELETE},
	{"f1",TOWNS_JISKEY_PF01},{"f2",TOWNS_JISKEY_PF02},{"f3",TOWNS_JISKEY_PF03},{"f4",TOWNS_JISKEY_PF04},{"f5",TOWNS_JISKEY_PF05},
	{"f6",TOWNS_JISKEY_PF06},{"f7",TOWNS_JISKEY_PF07},{"f8",TOWNS_JISKEY_PF08},{"f9",TOWNS_JISKEY_PF09},{"f10",TOWNS_JISKEY_PF10},
	{"minus",TOWNS_JISKEY_MINUS},
	{"equal",TOWNS_JISKEY_NUM_EQUAL},   // the JIS main block has no = key; the keypad = is the TOWNS key for it
	{"comma",TOWNS_JISKEY_COMMA},
	{"period",TOWNS_JISKEY_DOT},
	{"slash",TOWNS_JISKEY_SLASH},
	{"semicolon",TOWNS_JISKEY_SEMICOLON},
	{"colon",TOWNS_JISKEY_COLON},
	{"at",TOWNS_JISKEY_AT},
	{"leftbracket",TOWNS_JISKEY_LEFT_SQ_BRACKET},
	{"rightbracket",TOWNS_JISKEY_RIGHT_SQ_BRACKET},
	{"backslash",TOWNS_JISKEY_BACKSLASH},
	{"caret",TOWNS_JISKEY_HAT},
	{"underscore",TOWNS_JISKEY_DOUBLEQUOTE},   // the JIS "ro" key: _ with shift
	// TOWNS-only keys (12.6: machine-only keys use the machine's lower-case name).
	{"kana",TOWNS_JISKEY_HIRAGANA},
	{"kanji",TOWNS_JISKEY_KANA_KANJI},
	{"pf11",TOWNS_JISKEY_PF11},{"pf12",TOWNS_JISKEY_PF12},{"pf13",TOWNS_JISKEY_PF13},{"pf14",TOWNS_JISKEY_PF14},{"pf15",TOWNS_JISKEY_PF15},
	{"pf16",TOWNS_JISKEY_PF16},{"pf17",TOWNS_JISKEY_PF17},{"pf18",TOWNS_JISKEY_PF18},{"pf19",TOWNS_JISKEY_PF19},{"pf20",TOWNS_JISKEY_PF20},
	{"katakana",TOWNS_JISKEY_KATAKANA},
	{"kanji_dic",TOWNS_JISKEY_KANJI_DIC},
	{"convert",TOWNS_JISKEY_CONVERT},{"no_convert",TOWNS_JISKEY_NO_CONVERT},
	{"execute",TOWNS_JISKEY_EXECUTE},{"cancel",TOWNS_JISKEY_CANCEL},
	{"break",TOWNS_JISKEY_BREAK},{"copy",TOWNS_JISKEY_COPY},
	{"caps",TOWNS_JISKEY_CAPS},{"alt",TOWNS_JISKEY_ALT},
	{"hiragana",TOWNS_JISKEY_HIRAGANA},{"kana_kanji",TOWNS_JISKEY_KANA_KANJI},
	{"pf1",TOWNS_JISKEY_PF01},{"pf2",TOWNS_JISKEY_PF02},{"pf3",TOWNS_JISKEY_PF03},{"pf4",TOWNS_JISKEY_PF04},{"pf5",TOWNS_JISKEY_PF05},
	{"pf6",TOWNS_JISKEY_PF06},{"pf7",TOWNS_JISKEY_PF07},{"pf8",TOWNS_JISKEY_PF08},{"pf9",TOWNS_JISKEY_PF09},{"pf10",TOWNS_JISKEY_PF10},
	{"dot",TOWNS_JISKEY_DOT},{"hat",TOWNS_JISKEY_HAT},
	{"left_sq_bracket",TOWNS_JISKEY_LEFT_SQ_BRACKET},{"right_sq_bracket",TOWNS_JISKEY_RIGHT_SQ_BRACKET},
	{"doublequote",TOWNS_JISKEY_DOUBLEQUOTE},
};

/*! Case-insensitive key name -> TOWNS JIS key code, or TOWNS_JISKEY_NULL.
    Accepts the 12.6 names and aliases, and (deprecated) the TOWNSEMU names
    with or without the TOWNS_JISKEY_ prefix, e.g. RETURN, PF01, NUM_7. */
unsigned int KeyCodeFromName(const std::string &name)
{
	auto lower=Lower(name);
	if(0==lower.compare(0,13,"towns_jiskey_")) lower=lower.substr(13);
	if(lower.empty() || "null"==lower) return TOWNS_JISKEY_NULL;
	for(const auto &key : KEY_NAMES)
	{
		if(lower==key.name) return key.code;
	}
	return TownsStrToKeyCode("TOWNS_JISKEY_"+Upper(lower));
}

/*! Canonical lower-case name of a TOWNS JIS key code. */
std::string KeyNameFromCode(unsigned int code)
{
	for(const auto &key : KEY_NAMES)
	{
		if(code==key.code) return key.name;
	}
	auto name=Lower(TownsKeyCodeToStr(code));
	if(0==name.compare(0,13,"towns_jiskey_")) name=name.substr(13);
	return name;
}
bool IsSafeRelativePath(const std::string &text)
{
	const std::filesystem::path path=text;
	if(path.empty() || path.is_absolute() || path.has_root_name() || path.has_root_directory()) return false;
	for(const auto &component : path)
	{
		if("."==component || ".."==component) return false;
	}
	return true;
}
bool IsPathWithin(const std::filesystem::path &candidate,const std::filesystem::path &root)
{
	std::error_code error;
	const auto normalizedCandidate=std::filesystem::weakly_canonical(candidate,error);
	if(error) return false;
	const auto normalizedRoot=std::filesystem::weakly_canonical(root,error);
	if(error) return false;
	auto relative=std::filesystem::relative(normalizedCandidate,normalizedRoot,error);
	if(error) return false;
	return (!relative.is_absolute() && (relative.empty() || "."==relative || ".."!=*relative.begin()));
}

std::string HexBytes(const std::vector <unsigned char> &data)
{
	static const char hex[]="0123456789abcdef";
	std::string text;
	text.reserve(data.size()*2);
	for(auto byte : data)
	{
		text.push_back(hex[byte>>4]);
		text.push_back(hex[byte&15]);
	}
	return text;
}

std::string RgbHex(const Vec4ub &color)
{
	static const char hex[]="0123456789abcdef";
	std::string text="#";
	for(unsigned int component=0; component<3; ++component)
	{
		text.push_back(hex[color[component]>>4]);
		text.push_back(hex[color[component]&15]);
	}
	return text;
}

bool ParseHexBytes(const std::string &text,std::vector <unsigned char> &data)
{
	if(text.empty() || 0!=(text.size()&1)) return false;
	data.clear();
	data.reserve(text.size()/2);
	for(size_t i=0; i<text.size(); i+=2)
	{
		auto HexValue=[](char c)
		{
			if('0'<=c && c<='9') return c-'0';
			if('a'<=c && c<='f') return c-'a'+10;
			if('A'<=c && c<='F') return c-'A'+10;
			return -1;
		};
		const auto high=HexValue(text[i]);
		const auto low=HexValue(text[i+1]);
		if(0>high || 0>low) return false;
		data.push_back(static_cast<unsigned char>((high<<4)|low));
	}
	return true;
}

struct ArclOptions
{
	bool noWindow=false;
	bool mcp=false;
	bool profile=false;
	bool framesSpecified=false;
	uint64_t frames=60;
	std::set <std::string> mcpLayers={"control","l0"};
	std::filesystem::path outputDirectory="arcl-output";
	std::filesystem::path stateDirectory="arcl-state";
	std::vector <std::filesystem::path> allowRoots;
};

std::filesystem::path ExecutableDirectory(const char *argv0)
{
#ifdef _WIN32
	std::vector <wchar_t> modulePath(32768);
	const auto length=GetModuleFileNameW(nullptr,modulePath.data(),static_cast<DWORD>(modulePath.size()));
	if(0<length && length<modulePath.size())
	{
		return std::filesystem::path(std::wstring(modulePath.data(),length)).parent_path();
	}
#endif
	std::error_code error;
	const auto absolutePath=std::filesystem::absolute(argv0,error);
	if(!error) return absolutePath.parent_path();
	return std::filesystem::current_path(error);
}

enum ParseResult
{
	PARSE_OK,
	PARSE_ERROR,
	PARSE_HELP,
};

bool ParseMcpLayers(const std::string &text,std::set <std::string> &layers)
{
	if(text.empty() || ','==text.back()) return false;
	std::set <std::string> parsed;
	for(size_t begin=0; begin<text.size(); )
	{
		auto end=text.find(',',begin);
		if(std::string::npos==end) end=text.size();
		auto layer=text.substr(begin,end-begin);
		for(auto &c : layer) c=static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
		if(layer.empty() || ("control"!=layer && "l0"!=layer && "l1"!=layer && "l2"!=layer && "l3"!=layer && "l4"!=layer))
		{
			return false;
		}
		parsed.insert(layer);
		begin=end+1;
	}
	if(parsed.empty()) return false;
	parsed.insert("control");
	layers=std::move(parsed);
	return true;
}

ParseResult ParseOptions(int ac,char *av[],ArclOptions &options,std::vector <char *> &townsArgv)
{
	townsArgv.push_back(av[0]);
	for(int i=1; i<ac; ++i)
	{
		const std::string arg=av[i];
		if("--no-window"==arg)
		{
			options.noWindow=true;
		}
		else if("--arcl-profile"==arg)
		{
			options.profile=true;
		}
		else if("--mcp"==arg)
		{
			options.mcp=true;
		}
		else if("--mcp-layers"==arg)
		{
			if(i+1==ac || !ParseMcpLayers(av[++i],options.mcpLayers))
			{
				std::cerr << "--mcp-layers requires a non-empty comma-separated subset of control,l0,l1,l2,l3,l4." << std::endl;
				return PARSE_ERROR;
			}
		}
		else if("--arcl-output-dir"==arg || "--arcl-state-dir"==arg || "--arcl-allow-root"==arg)
		{
			if(i+1==ac)
			{
				std::cerr << arg << " requires a path." << std::endl;
				return PARSE_ERROR;
			}
			const std::filesystem::path path=av[++i];
			if("--arcl-output-dir"==arg) options.outputDirectory=path;
			else if("--arcl-state-dir"==arg) options.stateDirectory=path;
			else options.allowRoots.push_back(path);
		}
		else if("--arcl-frames"==arg)
		{
			if(i+1==ac)
			{
				std::cerr << "--arcl-frames requires a non-negative integer." << std::endl;
				return PARSE_ERROR;
			}
			char *endPtr=nullptr;
			const auto parsed=std::strtoull(av[++i],&endPtr,10);
			if('\0'!=*endPtr)
			{
				std::cerr << "--arcl-frames requires a non-negative integer." << std::endl;
				return PARSE_ERROR;
			}
			options.frames=parsed;
			options.framesSpecified=true;
		}
		else if("--arcl-help"==arg)
		{
			std::cout << "Usage: arcl_windows_fmtowns [--mcp] [--mcp-layers control,l0,...] [--arcl-output-dir DIR] [--arcl-state-dir DIR] [--arcl-allow-root DIR] [--no-window] [--arcl-frames N] [--arcl-profile] <TOWNSEMU options>" << std::endl;
			std::cout << "With a GUI, runs until the window closes unless --arcl-frames N is specified." << std::endl;
			return PARSE_HELP;
		}
		else
		{
			townsArgv.push_back(av[i]);
		}
	}
	return PARSE_OK;
}

template <class TownsClass>
class ArclSession
{
	TownsClass &towns;
	Outside_World &outsideWorld;
	Outside_World::Sound &sound;
	Outside_World::WindowInterface &window;
	const ArclOptions &options;
	TownsRender render;
	bool started=false;
	bool windowServicesOnVmThread=true;
	bool running=false;
	std::chrono::steady_clock::time_point profileStart;
	uint64_t vmRunNanoseconds=0,periodicNanoseconds=0,soundNanoseconds=0,deviceNanoseconds=0,publishNanoseconds=0,vmSlices=0;
	std::set <unsigned int> heldKeys;
	std::set <unsigned int> guiKeys;
	bool mouseLeft=false,mouseRight=false;
	int mousePort=-1,mouseDx=0,mouseDy=0;
	struct JoypadInput
	{
		bool a=false,b=false,left=false,right=false,up=false,down=false,run=false,pause=false,zoom=false;
	};
	JoypadInput joypads[2];
	JoypadInput guiJoypad;
	struct MemoryWatchpoint
	{
		int id=0;
		std::string type;
		unsigned int address=0;
		unsigned int length=0;
	};
	struct ExecutionBreakpoint
	{
		int id=0;
		unsigned int cs=0;
		unsigned int address=0;
	};
	int nextBreakpointId=1;
	/*! Options of one time-advancing call (12.3). */
	struct RunOptions
	{
		std::string textMatch;
		bool untilBreak=false;
		bool ignoreVmPause=false;
		bool noRender=false;
	};
	/*! What a time-advancing call did. */
	struct RunOutcome
	{
		uint64_t framesUsed=0;
		std::string stopReason="frames";
		std::string breakJson;     // the "break" object when stopReason is breakpoint
		std::string stopDetail;    // why the run stopped when stopReason is stopped
		uint64_t breakpointHits=0; // hits passed over because until_break was not given
		uint64_t ignoredVmPauses=0;
		uint64_t townsTime=0;
	};
	// text_match state: console text that appeared after the call (12.3).
	std::string textMatchPrevious;
	std::string textMatchNew;
	uint64_t textMatchGeneration=UINT64_MAX;
	struct Snapshot
	{
		std::vector <uint8_t> state;
		uint64_t frame=0;
		uint64_t serial=0;
		std::set <unsigned int> heldKeys;
		bool mouseLeft=false,mouseRight=false;
		int mousePort=-1,mouseDx=0,mouseDy=0;
		JoypadInput joypads[2];
	};
	// 12.3: the hit that stopped free running (arcl_resume), reported as
	// "break" by arcl_status and arcl_pause until time advances again.
	std::string freeRunBreakJson;
	std::vector <MemoryWatchpoint> memoryWatchpoints;
	std::vector <ExecutionBreakpoint> executionBreakpoints;
	std::map <std::string,Snapshot> snapshots;
	uint64_t nextSnapshotSerial=0;
	std::deque <Snapshot> rewindHistory;
	unsigned int speedPercent=100;
	std::chrono::steady_clock::time_point nextContinuousDeadline;

public:
	ArclSession(TownsClass &towns,Outside_World &outsideWorld,Outside_World::Sound &sound,Outside_World::WindowInterface &window,const ArclOptions &options)
		: towns(towns),outsideWorld(outsideWorld),sound(sound),window(window),options(options)
	{
	}

	std::string LayersJson(void) const
	{
		std::string json="[";
		for(const auto &layer : options.mcpLayers)
		{
			if(1<json.size()) json+=',';
			json+="\""+layer+"\"";
		}
		return json+"]";
	}

	/*! 12.2 common fields as JSON object members (no braces). */
	std::string Common(void) const
	{
		return "\"machine\":\"towns\",\"state\":\""+std::string(running ? "running" : "paused")+"\",\"running\":"+(running ? "true" : "false")+
			",\"frame\":"+std::to_string(ArclVmRunner::FrameFromTownsTime(towns.state.townsTime));
	}

	/*! A success payload: common fields plus the given members. */
	std::string Ok(const std::string &fields="") const
	{
		return "{"+Common()+(fields.empty() ? "" : ","+fields)+"}";
	}

	/*! A tool failure payload (12.1): {"error":{"code","message"}} plus the
	    common fields and optional extra members. */
	std::string Fail(const char code[],const std::string &message,const std::string &extra="") const
	{
		return "{\"error\":{\"code\":\""+std::string(code)+"\",\"message\":"+ArclJson::Quote(message)+"},"+Common()+(extra.empty() ? "" : ","+extra)+"}";
	}

	static bool IsError(const std::string &payload)
	{
		return 0==payload.compare(0,10,"{\"error\":{");
	}

	bool IsToolVisible(const std::string &name) const
	{
		const bool control=(
			"arcl_status"==name || "arcl_run"==name || "arcl_pause"==name || "arcl_resume"==name ||
			"arcl_reset"==name || "arcl_save_state"==name || "arcl_load_state"==name);
		const bool l0=(
			"arcl_screenshot"==name || "arcl_key"==name || "arcl_type"==name || "arcl_mouse"==name ||
			"arcl_joypad"==name || "arcl_input_macro"==name || "arcl_input_state"==name || "arcl_clear_input"==name || "arcl_audio_record"==name);
		const bool l1=("arcl_console_read"==name || "arcl_command"==name || "arcl_host_dir"==name || "arcl_mount"==name);
		const bool l2=(
			"arcl_registers"==name || "arcl_write_registers"==name || "arcl_read_mem"==name || "arcl_write_mem"==name ||
			"arcl_disasm"==name || "arcl_stack"==name || "arcl_breakpoint"==name || "arcl_step"==name);
		const bool l4=("arcl_snapshot"==name || "arcl_rewind"==name || "arcl_speed"==name);
		const bool l3=("arcl_video"==name || "arcl_palette"==name || "arcl_irq"==name || "arcl_dma"==name || "arcl_sprites"==name || "arcl_vram"==name || "towns_ym2612"==name || "towns_rf5c68"==name);
		return (control ||
			(l0 && options.mcpLayers.end()!=options.mcpLayers.find("l0")) ||
			(l1 && options.mcpLayers.end()!=options.mcpLayers.find("l1")) ||
			(l2 && options.mcpLayers.end()!=options.mcpLayers.find("l2")) ||
			(l4 && options.mcpLayers.end()!=options.mcpLayers.find("l4")) ||
			(l3 && options.mcpLayers.end()!=options.mcpLayers.find("l3")));
	}

	std::string VideoJson(void) const
	{
		const auto &crtc=towns.crtc;
		std::string pages="[";
		for(unsigned int page=0; page<2; ++page)
		{
			TownsCrtcBase::Layer layer;
			crtc.MakePageLayerInfo(layer,static_cast<unsigned char>(page));
			if(1<pages.size()) pages+=',';
			pages+="{\"index\":"+std::to_string(page)+",\"visible\":"+(crtc.state.ShowPage(page) ? "true" : "false")+
				",\"bits_per_pixel\":"+std::to_string(layer.bitsPerPixel)+",\"vram_address\":"+std::to_string(layer.VRAMAddr)+
				",\"vram_offset\":"+std::to_string(layer.VRAMOffset)+",\"bytes_per_line\":"+std::to_string(layer.bytesPerLine)+
				",\"origin\":{\"x\":"+std::to_string(layer.originOnMonitor.x())+",\"y\":"+std::to_string(layer.originOnMonitor.y())+"}"+
				",\"display_size\":{\"width\":"+std::to_string(layer.sizeOnMonitor.x())+",\"height\":"+std::to_string(layer.sizeOnMonitor.y())+"}"+
				",\"vram_coverage\":{\"width\":"+std::to_string(layer.VRAMCoverage1X.x())+",\"height\":"+std::to_string(layer.VRAMCoverage1X.y())+"}"+
				",\"zoom_2x\":{\"x\":"+std::to_string(layer.zoom2x.x())+",\"y\":"+std::to_string(layer.zoom2x.y())+"}}";
		}
		return "{\"machine\":\"towns\",\"state\":\""+std::string(running ? "running" : "paused")+"\",\"running\":"+(running ? "true" : "false")+",\"frame\":"+
			std::to_string(ArclVmRunner::FrameFromTownsTime(towns.state.townsTime))+",\"mode\":\""+
			(crtc.state.highResCRTCEnabled ? "high_resolution" : "standard")+"\",\"single_page\":"+(crtc.InSinglePageMode() ? "true" : "false")+
			",\"priority_page\":"+std::to_string(crtc.GetPriorityPage())+",\"effective_vram_bytes\":"+std::to_string(crtc.GetEffectiveVRAMSize())+
			",\"vsync\":"+std::string(crtc.state.VSYNC ? "true" : "false")+",\"pages\":"+pages+"]}";
	}

	std::string PaletteJson(const Value &args) const
	{
		const auto &crtc=towns.crtc;
		const auto requested=ArgString(args,"format");
		const auto priorityPage=crtc.GetPriorityPage();
		const auto format=(requested.empty() || "active"==requested ? (8<=crtc.GetPageBitsPerPixel(priorityPage) ? std::string("256") : std::string("16")) : requested);
		uint64_t page=priorityPage;
		if(ARG_BAD==ArgUnsigned(args,"page",page) || ("16"!=format && "256"!=format) || 1<page) return Fail("bad_argument","format must be active, 16 or 256 and page 0 or 1");
		const auto &palette=crtc.GetPalette();
		std::string entries="[";
		const auto count=("16"==format ? 16U : 256U);
		for(unsigned int index=0; index<count; ++index)
		{
			if(1<entries.size()) entries+=',';
			const auto &color=("16"==format ? palette.plt16[page][index] : palette.plt256[index]);
			entries+="{\"index\":"+std::to_string(index)+",\"rgb\":\""+RgbHex(color)+"\"}";
		}
		return "{\"machine\":\"towns\",\"state\":\""+std::string(running ? "running" : "paused")+"\",\"running\":"+(running ? "true" : "false")+",\"frame\":"+
			std::to_string(ArclVmRunner::FrameFromTownsTime(towns.state.townsTime))+",\"format\":\""+format+"\",\"page\":"+std::to_string(page)+",\"entries\":"+entries+"]}";
	}

	std::string IrqJson(void) const
	{
		std::string chips="[";
		std::string pending="[",inService="[",masked="[";
		for(unsigned int chip=0; chip<2; ++chip)
		{
			const auto &pic=towns.pic.state.i8259A[chip];
			if(0<chip) chips+=",";
			std::string requests="[",services="[",masks="[";
			for(unsigned int line=0; line<8; ++line)
			{
				const auto irq=chip*8+line;
				const auto requested=towns.pic.GetInterruptRequestBit(irq);
				const auto servicing=(0!=(pic.ISR&(1<<line)));
				const auto isMasked=(0!=(pic.IMR&(1<<line)));
				if(requested)
				{
					if(1<requests.size()) requests+=",";
					if(1<pending.size()) pending+=",";
					requests+=std::to_string(line);
					pending+=std::to_string(irq);
				}
				if(servicing)
				{
					if(1<services.size()) services+=",";
					if(1<inService.size()) inService+=",";
					services+=std::to_string(line);
					inService+=std::to_string(irq);
				}
				if(isMasked)
				{
					if(1<masks.size()) masks+=",";
					if(1<masked.size()) masked+=",";
					masks+=std::to_string(line);
					masked+=std::to_string(irq);
				}
			}
			chips+="{\"index\":"+std::to_string(chip)+",\"vector_base\":"+std::to_string(pic.GetT())+",\"requests\":"+requests+"],\"in_service\":"+services+"],\"masked\":"+masks+"]}";
		}
		return "{\"machine\":\"towns\",\"state\":\""+std::string(running ? "running" : "paused")+"\",\"running\":"+(running ? "true" : "false")+",\"frame\":"+
			std::to_string(ArclVmRunner::FrameFromTownsTime(towns.state.townsTime))+",\"cpu_interrupts_enabled\":"+(towns.CPU().GetIF() ? "true" : "false")+",\"pending_irqs\":"+pending+"],\"in_service_irqs\":"+inService+"],\"masked_irqs\":"+masked+"],\"chips\":"+chips+"]}";
	}

	std::string DmaJson(void) const
	{
		static const char *const deviceName[]={"floppy","scsi","printer","cdrom"};
		const auto &dmac=towns.dmac.state;
		std::string channels="[";
		for(unsigned int index=0; index<4; ++index)
		{
			const auto &channel=dmac.ch[index];
			if(0<index) channels+=",";
			const auto enabled=(0==(dmac.mask&(1<<index)));
			const auto requested=(0!=(dmac.req&(1<<index)));
			const auto remaining=channel.CountsAvailable();
			channels+="{\"index\":"+std::to_string(index)+",\"device\":\""+deviceName[index]+"\",\"enabled\":"+(enabled ? "true" : "false")+",\"requested\":"+(requested ? "true" : "false")+
				",\"terminal_count\":"+(channel.terminalCount ? "true" : "false")+",\"auto_initialize\":"+(channel.AUTI() ? "true" : "false")+",\"mode_control\":"+std::to_string(channel.modeCtrl)+
				",\"bytes_per_count\":"+std::to_string(channel.bytesPerCount)+",\"base_address\":"+std::to_string(channel.baseAddr)+",\"current_address\":"+std::to_string(channel.currentAddr)+
				",\"base_count\":"+std::to_string(channel.baseCount)+",\"current_count\":"+std::to_string(channel.currentCount)+",\"remaining_counts\":"+std::to_string(remaining)+",\"remaining_bytes\":"+std::to_string(remaining*channel.bytesPerCount)+"}";
		}
		return "{\"machine\":\"towns\",\"state\":\""+std::string(running ? "running" : "paused")+"\",\"running\":"+(running ? "true" : "false")+",\"frame\":"+
			std::to_string(ArclVmRunner::FrameFromTownsTime(towns.state.townsTime))+",\"transfer_bits\":"+std::to_string(dmac.bitSize)+",\"selected_channel\":"+std::to_string(dmac.SELCH)+
			",\"base_register_selected\":"+(dmac.BASE ? "true" : "false")+",\"device_control\":["+std::to_string(dmac.devCtrl[0])+","+std::to_string(dmac.devCtrl[1])+"],\"request_mask\":"+std::to_string(dmac.req)+",\"channel_mask\":"+std::to_string(dmac.mask)+",\"channels\":"+channels+"]}";
	}

	std::string SpritesJson(const Value &args) const
	{
		constexpr unsigned int MAX_SPRITES=128;
		uint64_t start=0,count=32;
		if(ARG_BAD==ArgUnsigned(args,"start",start) || ARG_BAD==ArgUnsigned(args,"count",count) ||
		   TownsSprite::MAX_NUM_SPRITE_INDEX<=start || 0==count || MAX_SPRITES<count || TownsSprite::MAX_NUM_SPRITE_INDEX-start<count)
		{
			return Fail("bad_argument","start must be 0-1023 and count 1-128 within the 1024 sprites");
		}
		const auto &state=towns.sprite.state;
		const auto enabled=(0!=(state.reg[TownsSprite::REG_CONTROL1]&0x80));
		const auto firstSprite=((state.reg[TownsSprite::REG_CONTROL1]<<8)|state.reg[TownsSprite::REG_CONTROL0])&0x3ff;
		const auto hOffset=((state.reg[TownsSprite::REG_HORIZONTAL_OFFSET1]<<8)|state.reg[TownsSprite::REG_HORIZONTAL_OFFSET0])&0x1ff;
		const auto vOffset=((state.reg[TownsSprite::REG_VERTICAL_OFFSET1]<<8)|state.reg[TownsSprite::REG_VERTICAL_OFFSET0])&0x1ff;
		std::string sprites="[";
		for(unsigned int index=static_cast<unsigned int>(start); index<start+count; ++index)
		{
			const auto *entry=towns.physMem.state.spriteRAM+TownsSprite::SPRITERAM_INDEX_OFFSET+(index<<3);
			const auto x=static_cast<unsigned int>(entry[0])|(static_cast<unsigned int>(entry[1])<<8);
			const auto y=static_cast<unsigned int>(entry[2])|(static_cast<unsigned int>(entry[3])<<8);
			const auto attr=static_cast<unsigned int>(entry[4])|(static_cast<unsigned int>(entry[5])<<8);
			const auto palette=static_cast<unsigned int>(entry[6])|(static_cast<unsigned int>(entry[7])<<8);
			if(1<sprites.size()) sprites+=",";
			sprites+="{\"index\":"+std::to_string(index)+",\"x\":"+std::to_string(x&0x1ff)+",\"y\":"+std::to_string(y&0x1ff)+",\"pattern\":"+std::to_string(attr&TownsSprite::ATTR_PAT_MASK)+
				",\"rotation\":"+std::to_string((attr&TownsSprite::ATTR_ROT_MASK)>>TownsSprite::ATTR_ROT_SHIFT)+",\"offset_applied\":"+(0!=(attr&TownsSprite::ATTR_OFFS) ? "true" : "false")+
				",\"scale_x\":"+(0!=(attr&TownsSprite::ATTR_SUX) ? "true" : "false")+",\"scale_y\":"+(0!=(attr&TownsSprite::ATTR_SUY) ? "true" : "false")+
				",\"palette\":"+std::to_string(palette&TownsSprite::PALETTE_INDEX_MASK)+",\"hidden\":"+(0!=(palette&TownsSprite::PALETTE_DISP) ? "true" : "false")+
				",\"color_table_enabled\":"+(0!=(palette&TownsSprite::PALETTE_CTEN) ? "true" : "false")+",\"sprite_y_scroll\":"+(0!=(palette&TownsSprite::PALETTE_SPYS) ? "true" : "false")+"}";
		}
		const auto displayPage=(enabled ? !state.page : (0!=(state.reg[TownsSprite::REG_DISPLAY_PAGE]&0x80)));
		return "{\"machine\":\"towns\",\"state\":\""+std::string(running ? "running" : "paused")+"\",\"running\":"+(running ? "true" : "false")+",\"frame\":"+
			std::to_string(ArclVmRunner::FrameFromTownsTime(towns.state.townsTime))+",\"enabled\":"+(enabled ? "true" : "false")+",\"active\":"+(enabled && state.screenModeAcceptsSprite ? "true" : "false")+
			",\"busy\":"+(state.spriteBusy ? "true" : "false")+",\"display_page\":"+(displayPage ? "true" : "false")+",\"first_sprite_index\":"+std::to_string(firstSprite)+",\"first_sprite_index_capture\":"+std::to_string(state.firstSpriteIndexCapture)+
			",\"horizontal_offset\":"+std::to_string(hOffset)+",\"vertical_offset\":"+std::to_string(vOffset)+",\"start\":"+std::to_string(start)+",\"count\":"+std::to_string(count)+",\"sprites\":"+sprites+"]}";
	}

	std::string VramJson(const Value &args) const
	{
		constexpr uint64_t MAX_VRAM_BYTES=4096;
		uint64_t offset=0,length=0;
		const auto vramBytes=towns.physMem.GetVRAMSize();
		if(ARG_OK!=ArgAddress(args,"offset",offset)) return Fail("bad_argument","offset must be an integer or a hex string with 0x, $ or h");
		if(ARG_OK!=ArgUnsigned(args,"length",length) || 0==length || MAX_VRAM_BYTES<length || vramBytes<=offset || length>vramBytes-offset)
		{
			return Fail("bad_argument","length must be 1-4096 and the range must lie inside the "+std::to_string(vramBytes)+"-byte VRAM");
		}
		std::vector <unsigned char> data;
		data.reserve(static_cast<size_t>(length));
		for(uint64_t i=0; i<length; ++i) data.push_back(towns.physMem.state.VRAM[offset+i]);
		return "{\"machine\":\"towns\",\"state\":\""+std::string(running ? "running" : "paused")+"\",\"running\":"+(running ? "true" : "false")+",\"frame\":"+
			std::to_string(ArclVmRunner::FrameFromTownsTime(towns.state.townsTime))+",\"offset\":\""+Hex(offset)+"\",\"length\":"+std::to_string(length)+",\"vram_bytes\":"+std::to_string(vramBytes)+
			",\"effective_vram_bytes\":"+std::to_string(towns.crtc.GetEffectiveVRAMSize())+",\"data\":\""+HexBytes(data)+"\"}";
	}

	std::string Ym2612Json(void) const
	{
		const auto &ym=towns.sound.state.ym2612;
		std::string channels="[";
		for(unsigned int index=0; index<YM2612::NUM_CHANNELS; ++index)
		{
			const auto &channel=ym.state.channels[index];
			if(0<index) channels+=",";
			channels+="{\"index\":"+std::to_string(index)+",\"playing\":"+(0!=(ym.state.playingCh&(1<<index)) ? "true" : "false")+",\"frequency_number\":"+std::to_string(channel.F_NUM)+",\"block\":"+std::to_string(channel.BLOCK)+",\"note\":"+std::to_string(channel.Note())+",\"feedback\":"+std::to_string(channel.FB)+",\"connection\":"+std::to_string(channel.CONNECT)+",\"pan_left\":"+(0!=channel.L ? "true" : "false")+",\"pan_right\":"+(0!=channel.R ? "true" : "false")+",\"ams\":"+std::to_string(channel.AMS)+",\"pms\":"+std::to_string(channel.PMS)+",\"key_slots\":"+std::to_string(channel.usingSlot)+"}";
		}
		return "{"+Common()+",\"playing_mask\":"+std::to_string(ym.state.playingCh)+",\"lfo\":"+(ym.state.LFO ? "true" : "false")+",\"timer_up\":["+(ym.state.timerUp[0] ? "true" : "false")+","+(ym.state.timerUp[1] ? "true" : "false")+"],\"channels\":"+channels+"]}";
	}

	std::string Rf5c68Json(void) const
	{
		const auto &pcm=towns.sound.state.rf5c68;
		std::string channels="[";
		for(unsigned int index=0; index<RF5C68::NUM_CHANNELS; ++index)
		{
			const auto &channel=pcm.state.ch[index];
			if(0<index) channels+=",";
			channels+="{\"index\":"+std::to_string(index)+",\"enabled\":"+(0==(pcm.state.chOnOff&(1<<index)) ? "true" : "false")+",\"envelope\":"+std::to_string(channel.ENV)+",\"pan\":"+std::to_string(channel.PAN)+",\"frequency\":"+std::to_string(channel.FD)+",\"loop_start\":"+std::to_string(channel.LS)+",\"play_pointer\":"+std::to_string(channel.playPtr)+",\"repeat\":"+(channel.repeatAfterThisSegment ? "true" : "false")+",\"irq_after_playback\":"+(channel.IRQAfterThisPlayBack ? "true" : "false")+"}";
		}
		return "{"+Common()+",\"playing\":"+(pcm.state.playing ? "true" : "false")+",\"channel_off_mask\":"+std::to_string(pcm.state.chOnOff)+",\"irq\":"+(pcm.state.IRQ() ? "true" : "false")+",\"irq_bank\":"+std::to_string(pcm.state.IRQBank)+",\"irq_bank_mask\":"+std::to_string(pcm.state.IRQBankMask)+",\"channels\":"+channels+"]}";
	}

	std::string RegistersJson(void) const
	{
		const auto &cpu=towns.CPU();
		const auto &state=cpu.state;
		// 12.4: register values are "0x" + lower-case hex strings like addresses.
		auto r32=[](const char name[],uint64_t value)
		{
			return "\""+std::string(name)+"\":\""+Hex(value)+"\"";
		};
		auto r16=[](const char name[],uint64_t value)
		{
			return "\""+std::string(name)+"\":\""+Hex(value,4)+"\"";
		};
		return "{\"machine\":\"towns\",\"state\":\""+std::string(running ? "running" : "paused")+"\",\"running\":"+(running ? "true" : "false")+",\"frame\":"+
			std::to_string(ArclVmRunner::FrameFromTownsTime(towns.state.townsTime))+",\"registers\":{"+r32("eax",state.EAX())+","+r32("ebx",state.EBX())+
			","+r32("ecx",state.ECX())+","+r32("edx",state.EDX())+","+r32("esi",state.ESI())+","+r32("edi",state.EDI())+
			","+r32("ebp",state.EBP())+","+r32("esp",state.ESP())+","+r32("eip",state.EIP)+","+r32("eflags",state.EFLAGS)+
			","+r16("cs",state.CS().value)+","+r16("ds",state.DS().value)+","+r16("es",state.ES().value)+","+r16("fs",state.FS().value)+
			","+r16("gs",state.GS().value)+","+r16("ss",state.SS().value)+","+r32("cr0",state.GetCR(0))+","+r32("cr2",state.GetCR(2))+","+r32("cr3",state.GetCR(3))+"}}";
	}

	std::string WriteRegistersJson(const Value &args)
	{
		auto &cpu=towns.CPU();
		// Check every value first so a bad one writes nothing.
		static const char *const names[]={"eax","ebx","ecx","edx","esi","edi","ebp","esp","eip","eflags"};
		uint64_t values[10]={0};
		bool given[10]={false};
		for(unsigned int i=0; i<10; ++i)
		{
			const auto status=ArgAddress(args,names[i],values[i]);
			if(ARG_BAD==status || (ARG_OK==status && 0xffffffffULL<values[i]))
			{
				return Fail("bad_argument",std::string(names[i])+" must be a 32-bit integer or a hex string with 0x, $ or h");
			}
			given[i]=(ARG_OK==status);
		}
		unsigned int *registers[10]={&cpu.state.EAX(),&cpu.state.EBX(),&cpu.state.ECX(),&cpu.state.EDX(),&cpu.state.ESI(),&cpu.state.EDI(),&cpu.state.EBP(),&cpu.state.ESP(),&cpu.state.EIP,&cpu.state.EFLAGS};
		std::string updated;
		for(unsigned int i=0; i<10; ++i)
		{
			if(!given[i]) continue;
			*registers[i]=static_cast<unsigned int>(values[i]);
			if(!updated.empty()) updated+=',';
			updated+="\""+std::string(names[i])+"\"";
		}
		cpu.state.EFLAGS=(cpu.state.EFLAGS&i486DXCommon::EFLAGS_MASK)|i486DXCommon::EFLAGS_ALWAYS_ON;
		if(updated.empty()) return Fail("bad_argument","give at least one of eax, ebx, ecx, edx, esi, edi, ebp, esp, eip, eflags");
		const auto registerJson=RegistersJson();
		return registerJson.substr(0,registerJson.size()-1)+",\"updated\":["+updated+"]}";
	}

	std::string ReadMemoryJson(const Value &args) const
	{
		constexpr uint64_t MAX_MEMORY_BYTES=4096;
		uint64_t address=0,length=0;
		if(ARG_OK!=ArgAddress(args,"address",address) || 0xffffffffULL<address) return Fail("bad_argument","address must be a 32-bit integer or a hex string with 0x, $ or h");
		if(ARG_OK!=ArgUnsigned(args,"length",length) || 0==length || MAX_MEMORY_BYTES<length || address+length-1>0xffffffffULL) return Fail("bad_argument","length must be 1-4096 and stay inside the 32-bit physical address space");
		std::vector <unsigned char> data;
		data.reserve(static_cast<size_t>(length));
		const auto debugBreakWasSet=towns.CheckDebugBreak();
		for(uint64_t i=0; i<length; ++i) data.push_back(static_cast<unsigned char>(towns.mem.FetchByte(static_cast<unsigned int>(address+i))));
		if(!debugBreakWasSet && towns.CheckDebugBreak()) towns.debugger.ClearStopFlag();
		return Ok("\"address\":\""+Hex(address)+"\",\"length\":"+std::to_string(length)+",\"address_space\":\"physical\",\"data\":\""+HexBytes(data)+"\"");
	}

	std::string WriteMemoryJson(const Value &args)
	{
		constexpr size_t MAX_MEMORY_BYTES=4096;
		uint64_t address=0;
		std::vector <unsigned char> data;
		if(ARG_OK!=ArgAddress(args,"address",address) || 0xffffffffULL<address) return Fail("bad_argument","address must be a 32-bit integer or a hex string with 0x, $ or h");
		// data is the 0.6 name; data_hex is the deprecated alias.
		const auto hex=(HasArg(args,"data") ? ArgString(args,"data") : ArgString(args,"data_hex"));
		if(!ParseHexBytes(hex,data) || MAX_MEMORY_BYTES<data.size() || address+data.size()-1>0xffffffffULL)
		{
			return Fail("bad_argument","data must be an even-length hex string of 1-4096 bytes inside the 32-bit physical address space");
		}
		const auto debugBreakWasSet=towns.CheckDebugBreak();
		for(size_t i=0; i<data.size(); ++i) towns.mem.StoreByte(static_cast<unsigned int>(address+i),data[i]);
		if(!debugBreakWasSet && towns.CheckDebugBreak()) towns.debugger.ClearStopFlag();
		return Ok("\"address\":\""+Hex(address)+"\",\"length\":"+std::to_string(data.size())+",\"address_space\":\"physical\"");
	}

	std::string DisasmJson(const Value &args) const
	{
		constexpr uint64_t MAX_DISASM_LINES=64;
		uint64_t offset=towns.CPU().state.EIP;
		uint64_t count=1;
		if(ARG_BAD==ArgAddress(args,"address",offset) || 0xffffffffULL<offset) return Fail("bad_argument","address must be an EIP offset: an integer or a hex string with 0x, $ or h");
		if(ARG_BAD==ArgUnsigned(args,"count",count) || 0==count || MAX_DISASM_LINES<count) return Fail("bad_argument","count must be 1-64");
		const auto &cpu=towns.CPU();
		std::string lines="[";
		for(uint64_t i=0; i<count; ++i)
		{
			i486DXCommon::InstructionAndOperand instOp;
			MemoryAccess::ConstMemoryWindow memWin;
			cpu.DebugFetchInstruction(memWin,instOp,cpu.state.CS(),static_cast<unsigned int>(offset),towns.mem);
			std::vector <unsigned char> bytes;
			for(unsigned int byte=0; byte<instOp.inst.numBytes; ++byte) bytes.push_back(static_cast<unsigned char>(cpu.DebugFetchByte(cpu.state.CS().addressSize,cpu.state.CS(),static_cast<unsigned int>(offset+byte),towns.mem)));
			if(1<lines.size()) lines+=',';
			lines+="{\"cs\":\""+Hex(cpu.state.CS().value,4)+"\",\"address\":\""+Hex(offset)+"\",\"bytes\":\""+HexBytes(bytes)+"\",\"text\":\""+
				JsonEscape(cpu.Disassemble(instOp.inst,instOp.op1,instOp.op2,cpu.state.CS(),static_cast<unsigned int>(offset),towns.mem,towns.debugger.GetSymTable(),towns.debugger.GetIOTable()))+"\"}";
			if(0==instOp.inst.numBytes || offset+instOp.inst.numBytes>0xffffffffULL) break;
			offset+=instOp.inst.numBytes;
		}
		return Ok("\"address_space\":\"cs:eip\",\"lines\":"+lines+"]");
	}

	std::string StackJson(const Value &args) const
	{
		constexpr uint64_t MAX_STACK_BYTES=4096;
		uint64_t bytes=128;
		if(ARG_BAD==ArgUnsigned(args,"length",bytes) || 0==bytes || MAX_STACK_BYTES<bytes) return Fail("bad_argument","length must be 1-4096");
		std::string lines="[";
		for(const auto &line : towns.GetStackText(static_cast<unsigned int>(bytes)))
		{
			if(1<lines.size()) lines+=',';
			lines+="\""+JsonEscape(line)+"\"";
		}
		return Ok("\"ss\":\""+Hex(towns.CPU().state.SS().value,4)+"\",\"esp\":\""+Hex(towns.CPU().state.ESP())+"\",\"length\":"+std::to_string(bytes)+",\"lines\":"+lines+"]");
	}

	void RebuildMemoryWatchpoints(void)
	{
		auto &cpu=towns.CPU();
		cpu.state.CSEIPWindow.CleanUp();
		cpu.state.SSESPWindow.CleanUp();
		for(const auto &watch : memoryWatchpoints)
		{
			for(unsigned int i=0; i<watch.length; ++i)
			{
				if("read"==watch.type || "access"==watch.type) i486DebugMemoryAccess::ClearBreakOnMemRead(towns.mem,watch.address+i);
				if("write"==watch.type || "access"==watch.type) i486DebugMemoryAccess::ClearBreakOnMemWrite(towns.mem,watch.address+i);
			}
		}
		for(const auto &watch : memoryWatchpoints)
		{
			for(unsigned int i=0; i<watch.length; ++i)
			{
				if("read"==watch.type || "access"==watch.type) i486DebugMemoryAccess::SetBreakOnMemRead(towns.mem,towns.debugger,watch.address+i,false);
				if("write"==watch.type || "access"==watch.type) i486DebugMemoryAccess::SetBreakOnMemWrite(towns.mem,towns.debugger,watch.address+i,false);
			}
		}
	}

	std::string BreakpointListJson(const std::string &extra="") const
	{
		std::string breakpoints="[";
		for(const auto &bp : executionBreakpoints)
		{
			if(1<breakpoints.size()) breakpoints+=',';
			breakpoints+="{\"id\":"+std::to_string(bp.id)+",\"type\":\"exec\",\"cs\":\""+Hex(bp.cs,4)+"\",\"address\":\""+Hex(bp.address)+"\",\"length\":1,\"address_space\":\"cs:eip\"}";
		}
		for(const auto &watch : memoryWatchpoints)
		{
			if(1<breakpoints.size()) breakpoints+=',';
			breakpoints+="{\"id\":"+std::to_string(watch.id)+",\"type\":\""+watch.type+"\",\"address\":\""+Hex(watch.address)+"\",\"length\":"+std::to_string(watch.length)+",\"address_space\":\"physical\"}";
		}
		return Ok((extra.empty() ? "" : extra+",")+"\"breakpoints\":"+breakpoints+"]");
	}

	void ClearWatchpointHooks(const MemoryWatchpoint &watch)
	{
		for(unsigned int i=0; i<watch.length; ++i)
		{
			if("read"==watch.type || "access"==watch.type) i486DebugMemoryAccess::ClearBreakOnMemRead(towns.mem,watch.address+i);
			if("write"==watch.type || "access"==watch.type) i486DebugMemoryAccess::ClearBreakOnMemWrite(towns.mem,watch.address+i);
		}
	}

	void RemoveExecutionBreakpoint(const ExecutionBreakpoint &bp)
	{
		i486Debugger::CS_EIP cseip;
		cseip.SEG=bp.cs;
		cseip.OFFSET=bp.address;
		towns.debugger.RemoveBreakPoint(cseip);
	}

	std::string BreakpointJson(const Value &args)
	{
		const auto action=ArgString(args,"action");
		if("list"==action) return BreakpointListJson();
		if("clear"==action)
		{
			for(const auto &bp : executionBreakpoints) RemoveExecutionBreakpoint(bp);
			executionBreakpoints.clear();
			for(const auto &watch : memoryWatchpoints) ClearWatchpointHooks(watch);
			memoryWatchpoints.clear();
			towns.debugger.ClearStopFlag();
			return BreakpointListJson();
		}
		if("add"!=action && "remove"!=action) return Fail("bad_argument","action must be add, remove, clear or list");

		if("remove"==action && (HasArg(args,"id") || HasArg(args,"bp_id")))
		{
			// 12.10: remove by id; bp_id is accepted as an alias.
			int64_t id=0;
			if(ARG_OK!=ArgInteger(args,(HasArg(args,"id") ? "id" : "bp_id"),id)) return Fail("bad_argument","id must be an integer");
			for(auto found=executionBreakpoints.begin(); found!=executionBreakpoints.end(); ++found)
			{
				if(found->id==id)
				{
					RemoveExecutionBreakpoint(*found);
					executionBreakpoints.erase(found);
					towns.debugger.ClearStopFlag();
					return BreakpointListJson("\"id\":"+std::to_string(id));
				}
			}
			for(auto found=memoryWatchpoints.begin(); found!=memoryWatchpoints.end(); ++found)
			{
				if(found->id==id)
				{
					ClearWatchpointHooks(*found);
					memoryWatchpoints.erase(found);
					RebuildMemoryWatchpoints();
					towns.debugger.ClearStopFlag();
					return BreakpointListJson("\"id\":"+std::to_string(id));
				}
			}
			return Fail("not_found","no breakpoint with id "+std::to_string(id));
		}

		uint64_t address=0,length=1,cs=towns.CPU().state.CS().value;
		const auto type=ArgString(args,"type");
		if("exec"!=type && "read"!=type && "write"!=type && "access"!=type) return Fail("bad_argument","type must be exec, read, write or access");
		if(ARG_OK!=ArgAddress(args,"address",address) || 0xffffffffULL<address) return Fail("bad_argument","address must be a 32-bit integer or a hex string with 0x, $ or h");
		if(ARG_BAD==ArgUnsigned(args,"length",length) || 0==length || 4096<length || address+length-1>0xffffffffULL) return Fail("bad_argument","length must be 1-4096");
		if(ARG_BAD==ArgAddress(args,"cs",cs) || 0xffffULL<cs) return Fail("bad_argument","cs must be a 16-bit selector");
		if("exec"==type && 1!=length) return Fail("bad_argument","an exec breakpoint has length 1");
		if("add"==action)
		{
			int id=0;
			if("exec"==type)
			{
				for(const auto &bp : executionBreakpoints)
				{
					if(bp.cs==cs && bp.address==address) return BreakpointListJson("\"id\":"+std::to_string(bp.id));
				}
				i486Debugger::CS_EIP cseip;
				cseip.SEG=static_cast<unsigned int>(cs);
				cseip.OFFSET=static_cast<unsigned int>(address);
				i486Debugger::BreakPointInfo info;
				towns.debugger.AddBreakPoint(cseip,info);
				id=nextBreakpointId++;
				executionBreakpoints.push_back({id,static_cast<unsigned int>(cs),static_cast<unsigned int>(address)});
			}
			else
			{
				for(const auto &watch : memoryWatchpoints)
				{
					if(watch.type==type && watch.address==address && watch.length==length) return BreakpointListJson("\"id\":"+std::to_string(watch.id));
				}
				id=nextBreakpointId++;
				memoryWatchpoints.push_back({id,type,static_cast<unsigned int>(address),static_cast<unsigned int>(length)});
				RebuildMemoryWatchpoints();
			}
			towns.debugger.ClearStopFlag();
			return BreakpointListJson("\"id\":"+std::to_string(id));
		}
		// Deprecated: remove by value (type + address (+cs) (+length)).
		int removedId=0;
		if("exec"==type)
		{
			auto found=std::find_if(executionBreakpoints.begin(),executionBreakpoints.end(),[&](const ExecutionBreakpoint &bp)
			{
				return bp.cs==cs && bp.address==address;
			});
			if(executionBreakpoints.end()==found) return Fail("not_found","no exec breakpoint at that cs:address");
			removedId=found->id;
			RemoveExecutionBreakpoint(*found);
			executionBreakpoints.erase(found);
		}
		else
		{
			auto found=std::find_if(memoryWatchpoints.begin(),memoryWatchpoints.end(),[&](const MemoryWatchpoint &watch)
			{
				return watch.type==type && watch.address==address && watch.length==length;
			});
			if(memoryWatchpoints.end()==found) return Fail("not_found","no "+type+" watchpoint with that address and length");
			removedId=found->id;
			ClearWatchpointHooks(*found);
			memoryWatchpoints.erase(found);
			RebuildMemoryWatchpoints();
		}
		towns.debugger.ClearStopFlag();
		return BreakpointListJson("\"id\":"+std::to_string(removedId));
	}

	/*! Classify the debug break that stopped RunToTime.  Returns true and
	    fills breakJson when it is a hit of one of our breakpoints or
	    watchpoints (12.10); returns false for any other debug break (the VM
	    pause request, core debugger events), with the reason in detail. */
	bool ClassifyBreak(std::string &breakJson,std::string &detail) const
	{
		const auto &state=towns.CPU().state;
		const std::string reason=towns.debugger.externalBreakReason;
		for(const auto &bp : executionBreakpoints)
		{
			if(reason.empty() && bp.cs==state.CS().value && bp.address==state.EIP)
			{
				breakJson="{\"id\":"+std::to_string(bp.id)+",\"type\":\"exec\",\"pc\":\""+Hex(bp.address)+"\",\"cs\":\""+Hex(bp.cs,4)+"\""+
					",\"address\":\""+Hex(bp.address)+"\",\"size\":1,\"value\":null,\"is_write\":false,\"description\":"+
					ArclJson::Quote("execution reached "+Hex(bp.address)+" in cs "+Hex(bp.cs,4)+" (breakpoint "+std::to_string(bp.id)+"); the instruction there has not run yet")+"}";
				return true;
			}
		}
		// Watchpoint messages from i486DebugMemoryAccess:
		//   "Memory Write BYTE PTR PHYS:[000C0000] (5A)"   (Read BYTE ends with "H)", DMA adds " **DMA**")
		const std::string readPrefix="Memory Read ",writePrefix="Memory Write ";
		const bool isWrite=(0==reason.compare(0,writePrefix.size(),writePrefix));
		const bool isRead=(0==reason.compare(0,readPrefix.size(),readPrefix));
		if(isWrite || isRead)
		{
			auto rest=reason.substr(isWrite ? writePrefix.size() : readPrefix.size());
			unsigned int size=0;
			if(0==rest.compare(0,5,"BYTE ")) size=1;
			else if(0==rest.compare(0,5,"WORD ")) size=2;
			else if(0==rest.compare(0,6,"DWORD ")) size=4;
			const auto open=rest.find('[');
			const auto close=rest.find(']');
			const auto valueOpen=rest.find('(',close);
			const auto valueClose=rest.find(')',valueOpen);
			uint64_t address=0,value=0;
			bool parsed=(0<size && std::string::npos!=open && std::string::npos!=close && open<close &&
			             ParseHexNumber(rest.substr(open+1,close-open-1)+"h",address));
			bool hasValue=false;
			if(parsed && std::string::npos!=valueOpen && std::string::npos!=valueClose)
			{
				auto text=rest.substr(valueOpen+1,valueClose-valueOpen-1);
				if(!text.empty() && ('H'==text.back() || 'h'==text.back())) text.pop_back();
				hasValue=ParseHexNumber(text+"h",value);
			}
			const bool dma=(std::string::npos!=reason.find("**DMA**"));
			if(parsed)
			{
				const MemoryWatchpoint *hit=nullptr;
				for(const auto &watch : memoryWatchpoints)
				{
					const bool typeMatches=("access"==watch.type || (isWrite ? "write"==watch.type : "read"==watch.type));
					if(typeMatches && address<static_cast<uint64_t>(watch.address)+watch.length && watch.address<address+size)
					{
						hit=&watch;
						break;
					}
				}
				if(nullptr!=hit)
				{
					std::string pc="null",cs="null",by=(dma ? "by DMA" : "by an instruction");
					if(!dma)
					{
						// The debugger logs CS:EIP before each instruction; the newest
						// entry is the instruction that made the access.
						auto log=const_cast <i486Debugger &>(towns.debugger).GetCSEIPLog(1);
						if(!log.empty())
						{
							pc="\""+Hex(log[0].OFFSET)+"\"";
							cs="\""+Hex(log[0].SEG,4)+"\"";
							by="by the instruction at "+Hex(log[0].SEG,4)+":"+Hex(log[0].OFFSET);
						}
					}
					const auto valueText=(hasValue ? Hex(value,size*2) : std::string("an unknown value"));
					breakJson="{\"id\":"+std::to_string(hit->id)+",\"type\":\""+hit->type+"\",\"pc\":"+pc+",\"cs\":"+cs+
						",\"address\":\""+Hex(address)+"\",\"size\":"+std::to_string(size)+",\"value\":"+(hasValue ? "\""+Hex(value,size*2)+"\"" : std::string("null"))+
						",\"is_write\":"+(isWrite ? "true" : "false")+",\"description\":"+
						ArclJson::Quote(std::string(isWrite ? "write of " : "read of ")+valueText+" ("+std::to_string(size)+(1==size ? " byte) " : " bytes) ")+
						(isWrite ? "to " : "from ")+"physical "+Hex(address)+" "+by+" (watchpoint "+std::to_string(hit->id)+")")+"}";
					return true;
				}
			}
		}
		detail=(reason.empty() ? std::string("debug break") : reason);
		return false;
	}

	std::string StepJson(void)
	{
		running=false;
		freeRunBreakJson.clear();
		if(towns.CheckDebugBreak()) towns.debugger.ClearStopFlag();
		const auto townsTimeBefore=towns.state.townsTime;
		towns.RunOneInstruction();
		towns.pic.ProcessIRQ(towns.CPU(),towns.mem);
		const auto registers=RegistersJson();
		return registers.substr(0,registers.size()-1)+",\"instructions\":1,\"frames_used\":0,\"stop_reason\":\"step\",\"towns_time_before\":"+std::to_string(townsTimeBefore)+",\"towns_time\":"+std::to_string(towns.state.townsTime)+"}";
	}

	std::string ConsoleLinesJson(bool clear) const
	{
		const auto text=towns.ConsoleRead(clear);
		std::string lines="[";
		for(size_t begin=0; begin<text.size(); )
		{
			auto end=text.find('\n',begin);
			if(std::string::npos==end) end=text.size();
			if(end>begin || end<text.size())
			{
				if(1<lines.size()) lines+=',';
				lines+="\""+JsonEscape(text.substr(begin,end-begin))+"\"";
			}
			if(end==text.size()) break;
			begin=end+1;
		}
		return lines+"]";
	}

	std::string ConsoleReadJson(const Value &args) const
	{
		return Ok("\"lines\":"+ConsoleLinesJson(ArgBool(args,"clear")));
	}

	void Start(bool startWindow=true)
	{
		if(started) return;
		windowServicesOnVmThread=startWindow;
		profileStart=std::chrono::steady_clock::now();
	outsideWorld.Start();
	if(""!=towns.var.startUpStateFName)
	{
		towns.LoadState(towns.var.startUpStateFName);
	}

	towns.sound.SetOutsideWorld(&sound);
	towns.sound.SetCDROMPointer(&towns.cdrom);
	towns.sound.SetSCSIPointer(&towns.scsi);
	sound.Start();
	if(startWindow) window.Start();
		towns.ForceRender(render,outsideWorld,window);
		started=true;
	}

	void Stop(bool stopWindow=true)
	{
		if(!started) return;
		if(stopWindow) window.Stop();
		sound.Stop();
		outsideWorld.Stop();
		started=false;
	}

	std::string StatusJson(void) const
	{
		unsigned int screenWidth=0,screenHeight=0;
		if(auto *capture=dynamic_cast <ArclCaptureHost::CaptureWindow *>(&window); nullptr!=capture)
		{
			ArclCaptureHost::CaptureWindow::FrameInfo frameInfo;
			if(capture->CopyLatestFrameInfo(frameInfo))
			{
				screenWidth=frameInfo.width;
				screenHeight=frameInfo.height;
			}
		}
		std::string features="\"named_states\",\"state_path\"";
		if(IsToolVisible("arcl_audio_record")) features+=",\"audio\"";
		if(IsToolVisible("arcl_console_read")) features+=",\"console\"";
		if(IsToolVisible("arcl_breakpoint")) features+=",\"watchpoints\"";
		if(IsToolVisible("arcl_snapshot")) features+=",\"snapshots\",\"rewind\"";
		const std::string breakField=(freeRunBreakJson.empty() ? std::string() : ",\"break\":"+freeRunBreakJson);
		return Ok("\"arcl_spec\":\"" ARCL_SPEC_VERSION "\",\"server\":{\"name\":\"" ARCL_SERVER_NAME "\",\"version\":\"" ARCL_SERVER_VERSION "\"},"
			"\"model\":\""+std::string(TownsTypeToStr(towns.townsType))+"\",\"window\":\""+
			(dynamic_cast <ArclNativeWindow *>(&window)!=nullptr ? (outsideWorld.closeWindow ? "closed" : "open") : "headless")+"\",\"layers\":"+LayersJson()+
			",\"fps\":60,\"screen\":{\"width\":"+std::to_string(screenWidth)+",\"height\":"+std::to_string(screenHeight)+"},\"features\":["+features+"]"+breakField);
	}

	void RunPeriodicServices(void)
	{
		const auto periodicStart=std::chrono::steady_clock::now();
		const auto soundStart=periodicStart;
		towns.ProcessSound(&outsideWorld);
		soundNanoseconds+=std::chrono::duration_cast <std::chrono::nanoseconds>(std::chrono::steady_clock::now()-soundStart).count();
		towns.cdrom.UpdateCDDAState(towns.state.townsTime);
		outsideWorld.ProcessAppSpecific(towns);
		if(towns.state.nextDevicePollingTime<towns.state.townsTime)
		{
			const auto deviceStart=std::chrono::steady_clock::now();
			outsideWorld.UpdateStatusBarInfo(towns);
			window.Communicate(&outsideWorld);
			outsideWorld.DevicePolling(towns);
			sound.Polling();
			towns.rex3586.Polling();
			towns.state.nextDevicePollingTime=towns.state.townsTime+FMTownsCommon::DEVICE_POLLING_INTERVAL;
			deviceNanoseconds+=std::chrono::duration_cast <std::chrono::nanoseconds>(std::chrono::steady_clock::now()-deviceStart).count();
		}
		towns.eventLog.Interval(towns);
		if(windowServicesOnVmThread) window.Interval();
		ApplyGuiInput();
		periodicNanoseconds+=std::chrono::duration_cast <std::chrono::nanoseconds>(std::chrono::steady_clock::now()-periodicStart).count();
	}

	/*! 12.3: advance up to frames virtual frames.  Breakpoint and watchpoint
	    hits stop only with untilBreak; otherwise they are counted and passed
	    over.  Other debug breaks (the VM pause request) and power off stop
	    the run as "stopped". */
	RunOutcome RunFramesOutcome(uint64_t frames,const RunOptions &runOptions=RunOptions())
	{
		// Rewind history is opt-in through arcl_rewind(checkpoint).  Saving a
		// complete VM state is never an implicit side effect of running.
		running=false;
		freeRunBreakJson.clear();
		if(towns.CheckDebugBreak()) towns.debugger.ClearStopFlag();
		const auto previousIgnoreVmPause=towns.var.ignoreVMPauseRequest;
		const auto ignoredVmPausesBefore=towns.var.ignoredVMPauseRequests;
		towns.var.ignoreVMPauseRequest=runOptions.ignoreVmPause;
		if(!runOptions.textMatch.empty()) TextMatchStart();
		ArclVmRunner runner;
		RunOutcome outcome;
		for(uint64_t i=0; i<frames; ++i)
		{
			const auto frameEnd=ArclVmRunner::NextFrameBoundary(towns.state.townsTime);
			while(towns.state.townsTime<frameEnd)
			{
				const auto sliceEnd=std::min<uint64_t>(frameEnd,towns.state.townsTime+1000000ULL);
				const auto vmRunStart=std::chrono::steady_clock::now();
				auto result=runner.RunToTime(towns,sliceEnd);
				while(ArclVmRunner::STOP_DEBUG_BREAK==result.stopReason && !runOptions.untilBreak)
				{
					std::string breakJson,detail;
					if(!ClassifyBreak(breakJson,detail)) break;
					++outcome.breakpointHits;
					towns.debugger.ClearStopFlag();
					result=runner.RunToTime(towns,sliceEnd);
				}
				vmRunNanoseconds+=std::chrono::duration_cast <std::chrono::nanoseconds>(std::chrono::steady_clock::now()-vmRunStart).count();
				++vmSlices;
				RunPeriodicServices();

				if(!runOptions.textMatch.empty() && TextMatchCheck(runOptions.textMatch))
				{
					outcome.stopReason="text_match";
					break;
				}
				if(ArclVmRunner::STOP_DEBUG_BREAK==result.stopReason)
				{
					if(ClassifyBreak(outcome.breakJson,outcome.stopDetail))
					{
						outcome.stopReason="breakpoint";
					}
					else
					{
						outcome.stopReason="stopped";
					}
					break;
				}
				if(ArclVmRunner::STOP_NONE!=result.stopReason || true==outsideWorld.closeWindow || true==towns.var.powerOff)
				{
					outcome.stopReason="stopped";
					outcome.stopDetail=(true==towns.var.powerOff ? "power off" : (true==outsideWorld.closeWindow ? "window closed" : "the emulator aborted"));
					break;
				}
			}
			if("frames"!=outcome.stopReason) break;

			++outcome.framesUsed;
			if(runOptions.noRender)
			{
				// Diagnostic runs may inspect CRTC state before a possibly-invalid
				// guest display geometry is composed into a host framebuffer.
			}
			else
			{
				if(nullptr!=dynamic_cast <ArclNativeWindow *>(&window))
				{
					const auto publishStart=std::chrono::steady_clock::now();
					window.SendNewImage(towns,outsideWorld.ImageNeedsFlip());
					publishNanoseconds+=std::chrono::duration_cast <std::chrono::nanoseconds>(std::chrono::steady_clock::now()-publishStart).count();
				}
				towns.ForceRender(render,outsideWorld,window);
			}
		}

		towns.var.ignoreVMPauseRequest=previousIgnoreVmPause;
		outcome.ignoredVmPauses=towns.var.ignoredVMPauseRequests-ignoredVmPausesBefore;
		outcome.townsTime=towns.state.townsTime;
		return outcome;
	}

	/*! The time-advance fields of a reply (frames_used, stop_reason, ...). */
	static std::string RunFields(const RunOutcome &outcome)
	{
		std::string fields="\"frames_used\":"+std::to_string(outcome.framesUsed)+",\"stop_reason\":\""+outcome.stopReason+"\"";
		if(!outcome.breakJson.empty()) fields+=",\"break\":"+outcome.breakJson;
		if(!outcome.stopDetail.empty()) fields+=",\"stop_detail\":"+ArclJson::Quote(outcome.stopDetail);
		if(0<outcome.breakpointHits) fields+=",\"breakpoint_hits\":"+std::to_string(outcome.breakpointHits);
		fields+=",\"towns_time\":"+std::to_string(outcome.townsTime)+",\"ignored_vm_pauses\":"+std::to_string(outcome.ignoredVmPauses);
		return fields;
	}

	std::string RunFramesJson(uint64_t frames,const RunOptions &runOptions=RunOptions())
	{
		const auto outcome=RunFramesOutcome(frames,runOptions);
		return Ok(RunFields(outcome));
	}

	/*! Bytes appended to the console between two reads of the bounded buffer
	    (which drops its oldest bytes past 64 KiB). */
	static std::string ConsoleAppended(const std::string &previous,const std::string &current)
	{
		if(previous.size()<=current.size() && 0==current.compare(0,previous.size(),previous)) return current.substr(previous.size());
		if(previous.empty()) return current;
		const auto anchorLength=std::min<size_t>(previous.size(),256);
		const auto anchor=previous.substr(previous.size()-anchorLength);
		const auto found=current.rfind(anchor);
		if(std::string::npos==found) return current;   // cleared, or more than the whole buffer arrived
		return current.substr(found+anchorLength);
	}

	void TextMatchStart(void)
	{
		textMatchPrevious=towns.ConsoleRead(false);
		textMatchGeneration=towns.ConsoleGeneration();
		textMatchNew.clear();
	}

	/*! True when textMatch occurs in console text that appeared after the
	    call started (12.3).  Text already in the buffer never matches. */
	bool TextMatchCheck(const std::string &textMatch)
	{
		const auto generation=towns.ConsoleGeneration();
		if(generation!=textMatchGeneration)
		{
			textMatchGeneration=generation;
			auto current=towns.ConsoleRead(false);
			textMatchNew+=ConsoleAppended(textMatchPrevious,current);
			textMatchPrevious=std::move(current);
			constexpr size_t MAX_NEW_TEXT=256*1024;
			if(MAX_NEW_TEXT<textMatchNew.size()) textMatchNew.erase(0,textMatchNew.size()-MAX_NEW_TEXT/2);
		}
		return std::string::npos!=textMatchNew.find(textMatch);
	}

	std::string PauseJson(void)
	{
		running=false;
		return StatusJson();
	}

	std::string ResumeJson(void)
	{
		running=true;
		freeRunBreakJson.clear();
		nextContinuousDeadline=std::chrono::steady_clock::now();
		return StatusJson();
	}

	bool IsRunning(void) const
	{
		return running;
	}

	std::string ProfileJson(void) const
	{
		const auto wallNanoseconds=std::chrono::duration_cast <std::chrono::nanoseconds>(std::chrono::steady_clock::now()-profileStart).count();
		auto milliseconds=[](uint64_t nanoseconds)
		{
			return std::to_string(nanoseconds/1000000ULL);
		};
		std::string gui="null";
		if(auto *nativeWindow=dynamic_cast <ArclNativeWindow *>(&window); nullptr!=nativeWindow)
		{
			const auto timing=nativeWindow->CopyTiming();
			gui="{\"intervals\":"+std::to_string(timing.intervals)+",\"interval_ms\":"+milliseconds(timing.intervalNanoseconds)+",\"renders\":"+std::to_string(timing.renders)+",\"render_ms\":"+milliseconds(timing.renderNanoseconds)+"}";
		}
		return "{\"wall_ms\":"+milliseconds(wallNanoseconds)+",\"vm_run_ms\":"+milliseconds(vmRunNanoseconds)+",\"periodic_ms\":"+milliseconds(periodicNanoseconds)+",\"sound_ms\":"+milliseconds(soundNanoseconds)+",\"device_ms\":"+milliseconds(deviceNanoseconds)+",\"publish_ms\":"+milliseconds(publishNanoseconds)+",\"vm_slices\":"+std::to_string(vmSlices)+",\"gui\":"+gui+"}";
	}

	void AdvanceContinuous(void)
	{
		// ARCL v0.6 12.3: a breakpoint or watchpoint hit during free running
		// stops the machine like a debugger (state "paused"); arcl_status and
		// arcl_pause then carry the hit as "break".
		RunOptions continuous;
		continuous.untilBreak=true;
		const auto outcome=RunFramesOutcome(1,continuous);
		running=("frames"==outcome.stopReason && !outsideWorld.closeWindow && !towns.var.powerOff);
		if("breakpoint"==outcome.stopReason) freeRunBreakJson=outcome.breakJson;
		if(running)
		{
			const auto frameDuration=std::chrono::nanoseconds(100000000000LL/(60*speedPercent));
			const auto now=std::chrono::steady_clock::now();
			nextContinuousDeadline+=frameDuration;
			if(now<nextContinuousDeadline)
			{
				std::this_thread::sleep_until(nextContinuousDeadline);
			}
			else
			{
				// Do not add a fresh full frame wait after a late VM iteration.
				nextContinuousDeadline=now;
			}
		}
	}

	ArclToolResult ScreenshotJson(const Value &args) const
	{
		auto *capture=dynamic_cast <ArclCaptureHost::CaptureWindow *>(&window);
		ArclCaptureHost::CaptureWindow::FrameInfo frameInfo;
		if(nullptr==capture || !capture->CopyLatestFrameInfo(frameInfo)) return Fail("busy","no composed frame is available yet; run a frame and try again");
		// Do not copy an arbitrary renderer buffer into the RPC path.  A malformed
		// CRTC state can transiently describe a very large image while an EGB call
		// is in progress; preserve the VM and report that state instead.
		constexpr uint64_t MAX_SOURCE_PIXELS=32ULL*1024ULL*1024ULL;
		if(0==frameInfo.width || 0==frameInfo.height ||
		   MAX_SOURCE_PIXELS<static_cast<uint64_t>(frameInfo.width)*frameInfo.height ||
		   static_cast<uint64_t>(frameInfo.rgbaBytes)!=static_cast<uint64_t>(frameInfo.width)*frameInfo.height*4)
		{
			return Fail("busy","the composed frame is not usable right now (the CRTC may be mid-change); run a frame and try again",
				"\"source_width\":"+std::to_string(frameInfo.width)+",\"source_height\":"+std::to_string(frameInfo.height)+",\"rgba_bytes\":"+std::to_string(frameInfo.rgbaBytes));
		}
		ArclCaptureHost::CaptureWindow::Frame frame;
		if(!capture->CopyLatestFrame(frame)) return Fail("busy","the capture buffer is busy; try again");

		uint64_t x=0,y=0,width=frame.width,height=frame.height,scale=1,gridSize=8;
		if(ARG_BAD==ArgUnsigned(args,"x",x) || ARG_BAD==ArgUnsigned(args,"y",y) || ARG_BAD==ArgUnsigned(args,"w",width) ||
		   ARG_BAD==ArgUnsigned(args,"h",height) || ARG_BAD==ArgUnsigned(args,"scale",scale) || ARG_BAD==ArgUnsigned(args,"grid_size",gridSize))
		{
			return Fail("bad_argument","x, y, w, h, scale and grid_size must be non-negative integers");
		}
		// grid: a number of source dots between the lines (0 = none), or true for grid_size (default 8).
		bool grid=ArgBool(args,"grid");
		if(HasArg(args,"grid") && !args.Find("grid")->IsBool())
		{
			if(HasArg(args,"grid_size")) return Fail("bad_argument","give grid as a number or grid_size, not both");
			if(ARG_BAD==ArgUnsigned(args,"grid",gridSize)) return Fail("bad_argument","grid must be a non-negative integer or a boolean");
			grid=(0<gridSize);
		}
		const auto relativePath=ArgString(args,"path");
		// 12.8: inline defaults to true, with or without a path.
		const auto inlineImage=ArgBool(args,"inline",true);
		const auto source="\"source_width\":"+std::to_string(frame.width)+",\"source_height\":"+std::to_string(frame.height);
		constexpr uint64_t MAX_OUTPUT_PIXELS=16ULL*1024ULL*1024ULL;
		if(0==width || 0==height || 0==scale || (grid && 0==gridSize) ||
		   x>=frame.width || y>=frame.height ||
		   width>frame.width-x || height>frame.height-y)
		{
			return Fail("bad_argument","the crop must lie inside the "+std::to_string(frame.width)+"x"+std::to_string(frame.height)+" source frame",source);
		}
		if(width>UINT64_MAX/scale || height>UINT64_MAX/scale ||
		   width*scale>UINT64_MAX/(height*scale) ||
		   MAX_OUTPUT_PIXELS<width*scale*height*scale)
		{
			return Fail("limit_exceeded","the output would exceed 16M pixels; crop (x, y, w, h) or lower scale",source);
		}
		if(!relativePath.empty() && !IsSafeRelativePath(relativePath)) return Fail("path_denied","path must be relative to the output folder, without . or .. parts");

		const auto outputWidth=static_cast<unsigned int>(width*scale);
		const auto outputHeight=static_cast<unsigned int>(height*scale);
		std::vector <unsigned char> output(static_cast<size_t>(outputWidth)*outputHeight*4);
		for(uint64_t outY=0; outY<outputHeight; ++outY)
		{
			for(uint64_t outX=0; outX<outputWidth; ++outX)
			{
				const auto source=((y+outY/scale)*frame.width+x+outX/scale)*4;
				const auto destination=(outY*outputWidth+outX)*4;
				for(unsigned int c=0; c<4; ++c) output[destination+c]=frame.rgba[source+c];
			}
		}
		if(grid)
		{
			for(uint64_t outY=0; outY<outputHeight; ++outY)
			{
				for(uint64_t outX=0; outX<outputWidth; ++outX)
				{
					if(0==(x+outX/scale)%gridSize || 0==(y+outY/scale)%gridSize)
					{
						const auto pixel=(outY*outputWidth+outX)*4;
						output[pixel]=255;
						output[pixel+1]=0;
						output[pixel+2]=255;
						output[pixel+3]=255;
					}
				}
			}
		}
		YsMemoryPngEncoder encoder;
		// The bundled encoder's repetition-reduction pass can take an unbounded
		// amount of time on display buffers with long uniform runs.  Screenshots
		// favor predictable RPC latency over PNG compression ratio.
		encoder.SetDontCompress(YSTRUE);
		if(YSOK!=encoder.Encode(outputWidth,outputHeight,8,6,output.data())) return Fail("internal","PNG encoding failed");
		std::string pathFields;
		if(!relativePath.empty())
		{
			const auto path=options.outputDirectory/std::filesystem::path(relativePath);
			std::error_code error;
			std::filesystem::create_directories(path.parent_path(),error);
			std::ofstream outputFile(path,std::ios::binary);
			outputFile.write(reinterpret_cast<const char *>(encoder.GetByteData()),static_cast<std::streamsize>(encoder.GetLength()));
			if(!outputFile.good()) return Fail("internal","cannot write "+path.string());
			pathFields=",\"path\":"+ArclJson::Quote(std::filesystem::absolute(path,error).string())+",\"managed_path\":"+ArclJson::Quote(relativePath);
		}
		ArclToolResult result(Ok(source+",\"x\":"+std::to_string(x)+",\"y\":"+std::to_string(y)+
			",\"w\":"+std::to_string(width)+",\"h\":"+std::to_string(height)+",\"scale\":"+std::to_string(scale)+
			",\"grid\":"+(grid ? "true" : "false")+",\"width\":"+std::to_string(outputWidth)+",\"height\":"+std::to_string(outputHeight)+",\"mime_type\":\"image/png\""+
			",\"inline\":"+(inlineImage ? "true" : "false")+pathFields));
		if(inlineImage) result.images.push_back({"image/png",Base64(encoder.GetByteData(),static_cast<size_t>(encoder.GetLength()))});
		return result;
	}

	/*! The most frames that one call may advance. */
	static constexpr uint64_t MAX_CALL_FRAMES=36000;
	/*! 12.1: above the limit is limit_exceeded, anything else that does not fit bad_argument. */
	std::string FailFrames(uint64_t frames,uint64_t limit=MAX_CALL_FRAMES)
	{
		return Fail(limit<frames ? "limit_exceeded" : "bad_argument","frames must be an integer from 1 to "+std::to_string(limit));
	}

	/*! 12.5 arcl_key.  tap holds the key for exactly frames frames, then
	    releases it without spending another frame. */
	std::string KeyJson(const Value &args)
	{
		const auto name=ArgString(args,"key");
		const auto action=ArgString(args,"action");
		uint64_t frames=1;
		if(ARG_BAD==ArgUnsigned(args,"frames",frames) || 0==frames || MAX_CALL_FRAMES<frames) return FailFrames(frames);
		if("press"!=action && "release"!=action && "tap"!=action) return Fail("bad_argument","action must be press, release or tap");
		const auto keyCode=KeyCodeFromName(name);
		if(TOWNS_JISKEY_NULL==keyCode) return Fail("unknown_key","unknown key name \""+name+"\"; see the TOWNS key list in readme.md");
		if("press"==action)
		{
			if(heldKeys.insert(keyCode).second && guiKeys.end()==guiKeys.find(keyCode)) towns.keyboard.PushFifo(TOWNS_KEYFLAG_JIS_PRESS,keyCode);
			return InputStateJson();
		}
		if("release"==action)
		{
			if(heldKeys.erase(keyCode) && guiKeys.end()==guiKeys.find(keyCode)) towns.keyboard.PushFifo(TOWNS_KEYFLAG_JIS_RELEASE,keyCode);
			return InputStateJson();
		}
		const bool wasHeld=(heldKeys.end()!=heldKeys.find(keyCode));
		if(!wasHeld)
		{
			// Held through ARCL's bookkeeping for the tap so the GUI merge in
			// the periodic services does not release it early.
			heldKeys.insert(keyCode);
			if(guiKeys.end()==guiKeys.find(keyCode)) towns.keyboard.PushFifo(TOWNS_KEYFLAG_JIS_PRESS,keyCode);
		}
		const auto outcome=RunFramesOutcome(frames);
		if(!wasHeld)
		{
			heldKeys.erase(keyCode);
			if(guiKeys.end()==guiKeys.find(keyCode)) towns.keyboard.PushFifo(TOWNS_KEYFLAG_JIS_RELEASE,keyCode);
		}
		return Ok(InputStateFields()+","+RunFields(outcome));
	}

	static const char *const *JoypadButtonNames(void)
	{
		static const char *const names[]={"up","down","left","right","a","b","run","pause","zoom",nullptr};
		return names;
	}

	/*! Canonical joypad button name (12.6), or "" when unknown. */
	static std::string CanonicalJoypadButton(const std::string &name)
	{
		const auto lower=Lower(name);
		if("start"==lower) return "run";
		if("select"==lower) return "pause";
		for(auto names=JoypadButtonNames(); nullptr!=*names; ++names)
		{
			if(lower==*names) return lower;
		}
		return "";
	}

	static bool &JoypadButton(JoypadInput &pad,const std::string &canonical)
	{
		if("up"==canonical) return pad.up;
		if("down"==canonical) return pad.down;
		if("left"==canonical) return pad.left;
		if("right"==canonical) return pad.right;
		if("a"==canonical) return pad.a;
		if("b"==canonical) return pad.b;
		if("run"==canonical) return pad.run;
		if("pause"==canonical) return pad.pause;
		return pad.zoom;
	}

	std::string InputStateFields(void) const
	{
		std::string keys;
		for(auto key : heldKeys)
		{
			if(!keys.empty()) keys+=",";
			keys+=ArclJson::Quote(KeyNameFromCode(key));
		}
		std::string held;
		for(unsigned int port=0; port<2; ++port)
		{
			auto pad=joypads[port];
			std::string buttons;
			for(auto names=JoypadButtonNames(); nullptr!=*names; ++names)
			{
				if(JoypadButton(pad,*names))
				{
					if(!buttons.empty()) buttons+=",";
					buttons+="\""+std::string(*names)+"\"";
				}
			}
			if(!held.empty()) held+=",";
			held+="["+buttons+"]";
		}
		std::string mouseButtons;
		if(mouseLeft) mouseButtons+="\"left\"";
		if(mouseRight) mouseButtons+=(mouseButtons.empty() ? "" : ",")+std::string("\"right\"");
		// 12.5: joypad = held button names per port (the old per-port boolean
		// objects "joypads" are gone from replies).
		return "\"keys\":["+keys+"],\"joypad\":["+held+"],\"mouse\":{\"port\":"+std::to_string(mousePort)+",\"dx\":"+std::to_string(mouseDx)+",\"dy\":"+std::to_string(mouseDy)+
			",\"left\":"+(mouseLeft ? "true" : "false")+",\"right\":"+(mouseRight ? "true" : "false")+",\"buttons\":["+mouseButtons+"]}";
	}

	std::string InputStateJson(void) const
	{
		return Ok(InputStateFields());
	}

	std::string ClearInputJson(void)
	{
		for(auto key : heldKeys) if(guiKeys.end()==guiKeys.find(key)) towns.keyboard.PushFifo(TOWNS_KEYFLAG_JIS_RELEASE,key);
		heldKeys.clear();
		mouseLeft=false;
		mouseRight=false;
		mouseDx=0;
		mouseDy=0;
		towns.SetMouseButtonState(false,false);
		towns.SetMouseMotion(0,0,0);
		towns.SetMouseMotion(1,0,0);
		for(unsigned int port=0; port<2; ++port)
		{
			joypads[port]=JoypadInput();
			ApplyGamePad(port);
		}
		return InputStateJson();
	}

	/*! 12.5 arcl_mouse {action move|press|release|tap, dx, dy, button, frames}.
	    Without action, the deprecated form {dx, dy, left, right} applies. */
	std::string MouseJson(const Value &args)
	{
		int64_t dx=0,dy=0;
		if(ARG_BAD==ArgInteger(args,"dx",dx) || ARG_BAD==ArgInteger(args,"dy",dy) || dx<-32767 || 32767<dx || dy<-32767 || 32767<dy)
		{
			return Fail("bad_argument","dx and dy must be integers from -32767 to 32767");
		}
		if(0>mousePort)
		{
			for(int port=0; port<2; ++port)
			{
				if(TownsGamePort::MOUSE==towns.gameport.state.ports[port].device)
				{
					mousePort=port;
					break;
				}
			}
		}
		if(0>mousePort) return Fail("unsupported","no game port has a mouse connected");
		const auto action=ArgString(args,"action");
		if(action.empty())
		{
			for(const char *button : {"left","right"})
			{
				if(HasArg(args,button) && !args.Find(button)->IsBool()) return Fail("bad_argument",std::string(button)+" must be a boolean");
			}
			if(HasArg(args,"left")) mouseLeft=ArgBool(args,"left");
			if(HasArg(args,"right")) mouseRight=ArgBool(args,"right");
			mouseDx=static_cast<int>(dx);
			mouseDy=static_cast<int>(dy);
			towns.SetMouseButtonState(mouseLeft,mouseRight);
			towns.SetMouseMotion(mousePort,mouseDx,mouseDy);
			return InputStateJson();
		}
		if("move"!=action && "press"!=action && "release"!=action && "tap"!=action) return Fail("bad_argument","action must be move, press, release or tap");
		const auto button=Lower(ArgString(args,"button","left"));
		if("left"!=button && "right"!=button) return Fail("bad_argument","button must be left or right");
		uint64_t frames=1;
		if(ARG_BAD==ArgUnsigned(args,"frames",frames) || 0==frames || MAX_CALL_FRAMES<frames) return FailFrames(frames);
		if("move"==action || HasArg(args,"dx") || HasArg(args,"dy"))
		{
			mouseDx=static_cast<int>(dx);
			mouseDy=static_cast<int>(dy);
			towns.SetMouseMotion(mousePort,mouseDx,mouseDy);
		}
		if("move"==action) return InputStateJson();
		auto &state=("left"==button ? mouseLeft : mouseRight);
		if("press"==action || "release"==action)
		{
			state=("press"==action);
			towns.SetMouseButtonState(mouseLeft,mouseRight);
			return InputStateJson();
		}
		const bool wasHeld=state;
		state=true;
		towns.SetMouseButtonState(mouseLeft,mouseRight);
		const auto outcome=RunFramesOutcome(frames);
		if(!wasHeld)
		{
			state=false;
			towns.SetMouseButtonState(mouseLeft,mouseRight);
		}
		return Ok(InputStateFields()+","+RunFields(outcome));
	}

	/*! 12.5 arcl_joypad {port, button, action, frames}.  Without button and
	    action, the deprecated per-button booleans apply. */
	std::string JoypadJson(const Value &args)
	{
		uint64_t port=0;
		if(ARG_BAD==ArgUnsigned(args,"port",port) || 1<port) return Fail("bad_argument","port must be 0 or 1");
		const auto device=towns.gameport.state.ports[port].device;
		if(TownsGamePort::GAMEPAD!=device && TownsGamePort::GAMEPAD_6BTN!=device && TownsGamePort::MARTYPAD!=device) return Fail("unsupported","no game pad is connected to port "+std::to_string(port));
		auto &pad=joypads[port];
		if(!HasArg(args,"button") && !HasArg(args,"action"))
		{
			bool any=false;
			for(auto names=JoypadButtonNames(); nullptr!=*names; ++names)
			{
				if(!HasArg(args,*names)) continue;
				if(!args.Find(*names)->IsBool()) return Fail("bad_argument",std::string(*names)+" must be a boolean");
				any=true;
			}
			if(!any) return Fail("bad_argument","button and action are required");
			for(auto names=JoypadButtonNames(); nullptr!=*names; ++names)
			{
				if(HasArg(args,*names)) JoypadButton(pad,*names)=ArgBool(args,*names);
			}
			ApplyGamePad(static_cast<unsigned int>(port));
			return InputStateJson();
		}
		const auto name=ArgString(args,"button");
		const auto action=ArgString(args,"action");
		uint64_t frames=1;
		if(ARG_BAD==ArgUnsigned(args,"frames",frames) || 0==frames || MAX_CALL_FRAMES<frames) return FailFrames(frames);
		if("press"!=action && "release"!=action && "tap"!=action) return Fail("bad_argument","action must be press, release or tap");
		const auto canonical=CanonicalJoypadButton(name);
		if(canonical.empty()) return Fail("unknown_key","unknown joypad button \""+name+"\"; use up, down, left, right, a, b, run, pause, zoom");
		auto &button=JoypadButton(pad,canonical);
		if("press"==action || "release"==action)
		{
			button=("press"==action);
			ApplyGamePad(static_cast<unsigned int>(port));
			return InputStateJson();
		}
		const bool wasHeld=button;
		button=true;
		ApplyGamePad(static_cast<unsigned int>(port));
		const auto outcome=RunFramesOutcome(frames);
		if(!wasHeld)
		{
			button=false;
			ApplyGamePad(static_cast<unsigned int>(port));
		}
		return Ok(InputStateFields()+","+RunFields(outcome));
	}

	struct TypeResult
	{
		size_t typed=0,dropped=0;
		bool advanced=false;
		RunOutcome outcome;
	};

	/*! Bytes the TOWNS keyboard FIFO needs for one translated character. */
	static unsigned int FifoBytesFor(const unsigned char keyCode[2])
	{
		unsigned int neededBytes=4;
		if(0!=(keyCode[0]&TOWNS_KEYFLAG_SHIFT)) neededBytes+=4;
		if(0!=(keyCode[0]&TOWNS_KEYFLAG_CTRL)) neededBytes+=4;
		return neededBytes;
	}

	/*! Types text through the keyboard FIFO.  The TOWNS keyboard FIFO is a
	    fixed 32-byte hardware buffer (TownsKeyboard::FIFO_BUF_LEN); a plain
	    key costs 4 bytes (press+release), a shifted or ctrl'd key up to 12.
	    PushFifo() silently drops pushes once the FIFO is full, so typing stops
	    before an overflow and the rest of the text is reported as dropped.
	    With framesPerCharacter, time advances after each character, so the
	    guest can drain the FIFO.  Returns false when a character cannot be
	    typed at all (nothing is typed then). */
	bool TypeText(const std::string &text,uint64_t framesPerCharacter,TypeResult &result,std::string &badCharacter)
	{
		for(const auto &c : text)
		{
			unsigned char keyCode[2];
			if(0x7f<static_cast<unsigned char>(c) || 0==TownsKeyboard::TranslateChar(keyCode,static_cast<unsigned char>(c)))
			{
				// Report the whole UTF-8 sequence, not one byte of it.
				const auto at=static_cast<size_t>(&c-text.data());
				const auto lead=static_cast<unsigned char>(c);
				const size_t length=(0xF0<=lead ? 4 : (0xE0<=lead ? 3 : (0xC0<=lead ? 2 : 1)));
				badCharacter=text.substr(at,length);
				return false;
			}
		}
		for(size_t i=0; i<text.size(); ++i)
		{
			unsigned char keyCode[2];
			TownsKeyboard::TranslateChar(keyCode,static_cast<unsigned char>(text[i]));
			const auto neededBytes=FifoBytesFor(keyCode);
			if(0<framesPerCharacter)
			{
				// Give the guest up to one second to make room.
				for(unsigned int wait=0; wait<60 && TownsKeyboard::FIFO_BUF_LEN<towns.keyboard.nFifoFilled+neededBytes && "frames"==result.outcome.stopReason; ++wait)
				{
					const auto step=RunFramesOutcome(1);
					result.outcome.framesUsed+=step.framesUsed;
					result.outcome.stopReason=step.stopReason;
					result.outcome.stopDetail=step.stopDetail;
					result.outcome.townsTime=step.townsTime;
					result.advanced=true;
				}
			}
			if("frames"!=result.outcome.stopReason || TownsKeyboard::FIFO_BUF_LEN<towns.keyboard.nFifoFilled+neededBytes)
			{
				result.dropped=text.size()-i;
				break;
			}
			towns.keyboard.TypeToFifo(keyCode);
			++result.typed;
			if(0<framesPerCharacter)
			{
				const auto step=RunFramesOutcome(framesPerCharacter);
				result.outcome.framesUsed+=step.framesUsed;
				result.outcome.stopReason=step.stopReason;
				result.outcome.stopDetail=step.stopDetail;
				result.outcome.breakpointHits+=step.breakpointHits;
				result.outcome.townsTime=step.townsTime;
				result.advanced=true;
			}
		}
		return true;
	}

	static std::string TypeFields(const TypeResult &result)
	{
		std::string fields="\"typed\":"+std::to_string(result.typed)+",\"dropped\":"+std::to_string(result.dropped)+",\"characters_queued\":"+std::to_string(result.typed);
		if(0<result.dropped) fields+=",\"characters_dropped\":"+std::to_string(result.dropped)+",\"warning\":\"keyboard_fifo_full\"";
		return fields;
	}

	/*! 12.5 arcl_type {text, frames?} -> typed, dropped (+ frames_used). */
	std::string TypeJson(const Value &args)
	{
		uint64_t frames=0;
		if(ARG_BAD==ArgUnsigned(args,"frames",frames) || (HasArg(args,"frames") && 0==frames) || MAX_CALL_FRAMES<frames) return FailFrames(frames);
		TypeResult result;
		std::string badCharacter;
		if(!TypeText(ArgString(args,"text"),frames,result,badCharacter))
		{
			return Fail("bad_argument","the text has a character the TOWNS keyboard cannot type (only printable ASCII, tab and return): "+ArclJson::Quote(badCharacter));
		}
		return Ok(TypeFields(result)+(result.advanced ? ","+RunFields(result.outcome) : std::string()));
	}

	std::string CommandJson(const Value &args)
	{
		const auto text=ArgString(args,"text");
		if(text.empty()) return Fail("bad_argument","text must be a non-empty command");
		uint64_t frames=60;
		if(ARG_BAD==ArgUnsigned(args,"frames",frames)) return Fail("bad_argument","frames must be a non-negative integer");
		if(0==frames) frames=60;
		if(MAX_CALL_FRAMES<frames) return FailFrames(frames);
		TypeResult typed;
		std::string badCharacter;
		if(!TypeText(text+"\r",0,typed,badCharacter))
		{
			return Fail("bad_argument","the command has a character the TOWNS keyboard cannot type: "+ArclJson::Quote(badCharacter));
		}
		// FreeTOWNSOS consumes this queue through its documented VM host interface.
		// Keyboard injection above remains the portable fallback for other guests.
		towns.var.consoleCmd.push_back(text+"\r");
		RunOptions runOptions;
		runOptions.textMatch=ArgString(args,"text_match");
		const auto outcome=RunFramesOutcome(frames,runOptions);
		return Ok(RunFields(outcome)+","+TypeFields(typed)+",\"command\":"+ArclJson::Quote(text)+",\"lines\":"+ConsoleLinesJson(false));
	}

	std::string HostDirJson(void) const
	{
		if(options.allowRoots.empty()) return Fail("path_denied","no --arcl-allow-root folder is configured");
		std::string directories="[";
		for(unsigned int i=0; i<TownsVnDrv::MAX_NUM_SHARED_DIRECTORIES; ++i)
		{
			const auto &directory=towns.vndrv.sharedDir[i];
			if(!directory.linked || directory.hostPath.empty()) continue;
			bool allowed=false;
			for(const auto &root : options.allowRoots)
			{
				if(IsPathWithin(directory.hostPath,root))
				{
					allowed=true;
					break;
				}
			}
			if(!allowed) continue;
			if(1<directories.size()) directories+=',';
			directories+="{\"index\":"+std::to_string(i)+",\"path\":\""+JsonEscape(directory.hostPath)+"\"}";
		}
		return "{\"machine\":\"towns\",\"state\":\""+std::string(running ? "running" : "paused")+"\",\"running\":"+(running ? "true" : "false")+",\"frame\":"+
			std::to_string(ArclVmRunner::FrameFromTownsTime(towns.state.townsTime))+",\"directories\":"+directories+"]}";
	}

	std::string ResolveAllowedPath(const std::string &text) const
	{
		if(text.empty() || options.allowRoots.empty()) return "";
		const std::filesystem::path requested(text);
		for(const auto &root : options.allowRoots)
		{
			const auto candidate=(requested.is_absolute() ? requested : root/requested);
			if(IsPathWithin(candidate,root) && std::filesystem::is_regular_file(candidate))
			{
				return std::filesystem::weakly_canonical(candidate).string();
			}
		}
		return "";
	}

	/*! A host file for writing: inside an allow root, its folder created
	    there when missing.  "" when not allowed. */
	std::string ResolveAllowedSavePath(const std::string &text) const
	{
		if(text.empty() || options.allowRoots.empty()) return "";
		const std::filesystem::path requested(text);
		for(const auto &root : options.allowRoots)
		{
			const auto candidate=(requested.is_absolute() ? requested : root/requested);
			if(IsPathWithin(candidate,root) && !std::filesystem::is_directory(candidate))
			{
				std::error_code error;
				std::filesystem::create_directories(candidate.parent_path(),error);
				const auto canonical=std::filesystem::weakly_canonical(candidate,error);
				if(!error && IsPathWithin(canonical,root)) return canonical.string();
			}
		}
		return "";
	}

	std::string MountJson(const Value &args)
	{
		running=false;
		const auto kind=ArgString(args,"kind");
		const auto action=ArgString(args,"action");
		if("floppy"!=kind && "cd"!=kind) return Fail("bad_argument","kind must be floppy or cd");
		uint64_t drive=0;
		if(ARG_BAD==ArgUnsigned(args,"drive",drive) || 3<drive) return Fail("bad_argument","drive must be 0-3");
		if("eject"==action)
		{
			if("floppy"==kind)
			{
				towns.fdc.Eject(static_cast<unsigned int>(drive));
			}
			else
			{
				towns.cdrom.Eject();
			}
		}
		else if("mount"==action)
		{
			const auto path=ResolveAllowedPath(ArgString(args,"path"));
			if(path.empty()) return Fail("path_denied","path must name an existing image file inside an --arcl-allow-root folder");
			bool mounted=false;
			if("floppy"==kind)
			{
				mounted=towns.fdc.LoadD77orRDDorRAW(static_cast<unsigned int>(drive),path.c_str(),towns.state.townsTime,false);
			}
			else
			{
				mounted=(DiscImage::ERROR_NOERROR==towns.cdrom.LoadDiscImage(path));
			}
			if(!mounted) return Fail("bad_argument","the image could not be mounted: "+path);
		}
		else return Fail("bad_argument","action must be mount or eject");
		return Ok("\"kind\":\""+kind+"\",\"action\":\""+action+"\"");
	}

	/*! 12.8 arcl_audio_record: advance frames frames while recording. */
	std::string AudioRecordJson(const Value &args)
	{
		constexpr uint64_t MAX_RECORD_FRAMES=3600;
		uint64_t frames=0;
		if(ARG_OK!=ArgUnsigned(args,"frames",frames) || 0==frames || MAX_RECORD_FRAMES<frames) return FailFrames(frames,MAX_RECORD_FRAMES);
		const auto relativePath=ArgString(args,"path");
		if(!relativePath.empty() && !IsSafeRelativePath(relativePath)) return Fail("path_denied","path must be relative to the output folder, without . or .. parts");
		towns.sound.StartRecording();
		const auto outcome=RunFramesOutcome(frames);
		towns.sound.EndRecording();
		const auto &wave=towns.sound.FMPCMrecording;
		uint64_t peak=0;
		long double sumSquares=0;
		int64_t firstSound=-1;
		for(size_t i=0; i+1<wave.size(); i+=2)
		{
			const auto sample=static_cast<int16_t>(unsigned(wave[i])|(unsigned(wave[i+1])<<8));
			const auto magnitude=static_cast<uint64_t>(sample<0 ? -static_cast<int32_t>(sample) : sample);
			peak=std::max(peak,magnitude);
			sumSquares+=static_cast<long double>(sample)*sample;
			if(0>firstSound && 0!=sample) firstSound=static_cast<int64_t>(i/4);   // index of the stereo sample frame
		}
		const auto samples=wave.size()/4;
		const auto rms=(wave.empty() ? 0.0 : std::sqrt(static_cast<double>(sumSquares/(wave.size()/2))));
		std::string pathFields;
		if(!relativePath.empty())
		{
			const auto path=options.outputDirectory/std::filesystem::path(relativePath);
			std::error_code error;
			std::filesystem::create_directories(path.parent_path(),error);
			if(!towns.sound.SaveRecording(path.string())) return Fail("internal","cannot write "+path.string());
			pathFields=",\"path\":"+ArclJson::Quote(std::filesystem::absolute(path,error).string())+",\"managed_path\":"+ArclJson::Quote(relativePath);
		}
		return Ok(RunFields(outcome)+",\"rate\":44100,\"sample_rate\":44100,\"channels\":2,\"samples\":"+
			std::to_string(samples)+",\"peak\":"+std::to_string(peak)+",\"rms\":"+std::to_string(rms)+",\"silent\":"+(0==peak ? "true" : "false")+
			",\"first_sound_sample\":"+(0>firstSound ? std::string("null") : std::to_string(firstSound))+pathFields);
	}

	/*! The machine state says that a key is down, not that ARCL holds it.  A
	    state file therefore ends with the input that was held, after an empty
	    block, at which every version of LoadState stops reading:
	    u32 0, the input as text, its length as u32, "ARCLHELD". */
	static const char *HeldInputMark(void)
	{
		return "ARCLHELD";
	}

	bool AppendHeldInput(const std::string &path)
	{
		std::string text=std::to_string(mouseLeft)+" "+std::to_string(mouseRight)+" "+std::to_string(mousePort)+" "+std::to_string(mouseDx)+" "+std::to_string(mouseDy);
		for(auto &pad : joypads)
		{
			for(auto names=JoypadButtonNames(); nullptr!=*names; ++names) text+=JoypadButton(pad,*names) ? " 1" : " 0";
		}
		text+=" "+std::to_string(heldKeys.size());
		for(const auto key : heldKeys) text+=" "+std::to_string(key);
		const uint32_t none=0,length=static_cast<uint32_t>(text.size());
		std::ofstream file(path,std::ios::binary|std::ios::app);
		file.write(reinterpret_cast<const char *>(&none),4);
		file.write(text.data(),length);
		file.write(reinterpret_cast<const char *>(&length),4);
		file.write(HeldInputMark(),8);
		file.close();
		return !file.fail();
	}

	/*! false for a file without it, from an older version or from Tsugaru. */
	static bool ReadHeldInput(const std::string &path,Snapshot &held)
	{
		std::ifstream file(path,std::ios::binary|std::ios::ate);
		const auto size=static_cast<int64_t>(file.tellg());
		if(!file || size<16) return false;
		uint32_t length=0;
		char mark[8]={};
		file.seekg(size-12);
		file.read(reinterpret_cast<char *>(&length),4);
		file.read(mark,8);
		if(!file || std::string(mark,8)!=HeldInputMark() || size-16<static_cast<int64_t>(length)) return false;
		std::string text(length,' ');
		file.seekg(size-12-static_cast<int64_t>(length));
		file.read(&text[0],length);
		std::istringstream in(text);
		Snapshot read;
		in >> read.mouseLeft >> read.mouseRight >> read.mousePort >> read.mouseDx >> read.mouseDy;
		for(auto &pad : read.joypads)
		{
			for(auto names=JoypadButtonNames(); nullptr!=*names; ++names)
			{
				bool down=false;
				in >> down;
				JoypadButton(pad,*names)=down;
			}
		}
		size_t count=0;
		in >> count;
		for(size_t i=0; i<count && in; ++i)
		{
			unsigned int key=0;
			if(in >> key) read.heldKeys.insert(key);
		}
		if(!file || !in || read.mousePort< -1 || 1<read.mousePort) return false;
		held=std::move(read);
		return true;
	}

	/*! 12.9 save/load: slot = [A-Za-z0-9_-]{1,64}, a file in the state folder;
	    or path = a host file inside an allow root.  Give one of them. */
	std::string StateJson(const Value &args,bool load)
	{
		running=false;
		const bool hasSlot=HasArg(args,"slot"),hasPath=HasArg(args,"path");
		if(hasSlot==hasPath) return Fail("bad_argument","give either slot (a name) or path (a file inside an allow root)");
		std::string slot,path;
		if(hasSlot)
		{
			slot=ArgString(args,"slot");
			if(slot.empty() || 64<slot.size() || slot.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_-")!=std::string::npos)
			{
				return Fail("bad_argument","slot must be 1-64 characters of A-Z, a-z, 0-9, _ and -");
			}
			std::error_code error;
			std::filesystem::create_directories(options.stateDirectory,error);
			path=std::filesystem::absolute(options.stateDirectory/(slot+".tstate"),error).string();
		}
		else
		{
			path=(load ? ResolveAllowedPath(ArgString(args,"path")) : ResolveAllowedSavePath(ArgString(args,"path")));
			if(path.empty()) return Fail("path_denied","path must be "+std::string(load ? "an existing file" : "a file")+" inside an --arcl-allow-root folder");
		}
		if(load && !std::filesystem::is_regular_file(path)) return Fail("not_found","no saved state "+(hasSlot ? "in slot "+slot : path));
		const auto ok=(load ? towns.LoadState(path) : (towns.SaveState(path) && AppendHeldInput(path)));
		if(!ok) return Fail("internal",std::string(load ? "cannot load the state from " : "cannot save the state to ")+path);
		if(load)
		{
			Snapshot held;
			if(ReadHeldInput(path,held)) RestoreSnapshotInput(held);
			towns.debugger.ClearStopFlag();
			towns.ForceRender(render,outsideWorld,window);
		}
		return Ok((hasSlot ? "\"slot\":"+ArclJson::Quote(slot)+"," : std::string())+"\"path\":"+ArclJson::Quote(path));
	}

	uint64_t SnapshotBytes(void) const
	{
		uint64_t bytes=0;
		for(const auto &snapshot : snapshots) bytes+=snapshot.second.state.size();
		return bytes;
	}

	uint64_t RewindBytes(void) const
	{
		uint64_t bytes=0;
		for(const auto &snapshot : rewindHistory) bytes+=snapshot.state.size();
		return bytes;
	}

	Snapshot CaptureSnapshot(void)
	{
		Snapshot snapshot;
		snapshot.state=towns.SaveStateMem();
		snapshot.frame=ArclVmRunner::FrameFromTownsTime(towns.state.townsTime);
		snapshot.serial=++nextSnapshotSerial;
		snapshot.heldKeys=heldKeys;
		snapshot.mouseLeft=mouseLeft;
		snapshot.mouseRight=mouseRight;
		snapshot.mousePort=mousePort;
		snapshot.mouseDx=mouseDx;
		snapshot.mouseDy=mouseDy;
		for(unsigned int port=0; port<2; ++port) snapshot.joypads[port]=joypads[port];
		return snapshot;
	}

	bool RecordRewindCheckpoint(std::vector <uint64_t> *evicted=nullptr)
	{
		constexpr uint64_t MAX_REWIND_BYTES=256ULL*1024ULL*1024ULL;
		constexpr size_t MAX_REWIND_SNAPSHOTS=8;
		auto snapshot=CaptureSnapshot();
		if(snapshot.state.empty() || MAX_REWIND_BYTES<snapshot.state.size()) return false;
		while(!rewindHistory.empty() && (MAX_REWIND_SNAPSHOTS<=rewindHistory.size() || MAX_REWIND_BYTES-RewindBytes()<snapshot.state.size()))
		{
			if(nullptr!=evicted) evicted->push_back(rewindHistory.front().frame);
			rewindHistory.pop_front();
		}
		if(MAX_REWIND_BYTES-RewindBytes()<snapshot.state.size()) return false;
		rewindHistory.push_back(std::move(snapshot));
		return true;
	}

	std::string RewindSummaryJson(const std::vector <uint64_t> &evicted={}) const
	{
		constexpr uint64_t MAX_REWIND_BYTES=256ULL*1024ULL*1024ULL;
		constexpr size_t MAX_REWIND_SNAPSHOTS=8;
		std::string history="[",evictedFrames="[";
		for(const auto &snapshot : rewindHistory)
		{
			if(1<history.size()) history+=",";
			history+="{\"frame\":"+std::to_string(snapshot.frame)+",\"bytes\":"+std::to_string(snapshot.state.size())+"}";
		}
		for(const auto frame : evicted)
		{
			if(1<evictedFrames.size()) evictedFrames+=",";
			evictedFrames+=std::to_string(frame);
		}
		return "{\"machine\":\"towns\",\"state\":\"paused\",\"running\":false,\"frame\":"+std::to_string(ArclVmRunner::FrameFromTownsTime(towns.state.townsTime))+
			",\"history\":"+history+"],\"used_bytes\":"+std::to_string(RewindBytes())+",\"max_bytes\":"+std::to_string(MAX_REWIND_BYTES)+",\"max_slots\":"+std::to_string(MAX_REWIND_SNAPSHOTS)+",\"evicted_frames\":"+evictedFrames+"]}";
	}

	std::string RewindJson(const Value &args)
	{
		running=false;
		const auto action=ArgString(args,"action");
		if("list"==action) return RewindSummaryJson();
		if("clear"==action)
		{
			rewindHistory.clear();
			return RewindSummaryJson();
		}
		if("checkpoint"==action)
		{
			std::vector <uint64_t> evicted;
			if(!RecordRewindCheckpoint(&evicted)) return Fail("limit_exceeded","the state does not fit the 256 MiB rewind history");
			return RewindSummaryJson(evicted);
		}
		uint64_t steps=1;
		if("rewind"!=action) return Fail("bad_argument","action must be list, checkpoint, rewind or clear");
		if(ARG_BAD==ArgUnsigned(args,"steps",steps) || 0==steps) return Fail("bad_argument","steps must be 1-8");
		if(rewindHistory.size()<steps) return Fail("not_found","the history holds only "+std::to_string(rewindHistory.size())+" checkpoint(s)");
		const auto target=rewindHistory.size()-static_cast<size_t>(steps);
		if(!towns.LoadStateMem(rewindHistory[target].state)) return Fail("internal","the checkpoint could not be loaded");
		RestoreSnapshotInput(rewindHistory[target]);
		towns.debugger.ClearStopFlag();
		towns.ForceRender(render,outsideWorld,window);
		const auto restoredFrame=rewindHistory[target].frame;
		rewindHistory.erase(rewindHistory.begin()+static_cast<std::ptrdiff_t>(target),rewindHistory.end());
		const auto summary=RewindSummaryJson();
		return summary.substr(0,summary.size()-1)+",\"restored_frame\":"+std::to_string(restoredFrame)+"}";
	}

	std::string SpeedJson(const Value &args)
	{
		uint64_t percent=0;
		const auto status=ArgUnsigned(args,"percent",percent);
		if(ARG_BAD==status || (ARG_OK==status && (0==percent || 1000<percent))) return Fail("bad_argument","percent must be 1-1000");
		if(ARG_OK==status)
		{
			speedPercent=static_cast<unsigned int>(percent);
			nextContinuousDeadline=std::chrono::steady_clock::now();
		}
		return "{\"machine\":\"towns\",\"state\":\""+std::string(running ? "running" : "paused")+"\",\"running\":"+(running ? "true" : "false")+",\"frame\":"+std::to_string(ArclVmRunner::FrameFromTownsTime(towns.state.townsTime))+",\"percent\":"+std::to_string(speedPercent)+"}";
	}

	std::string SnapshotSummaryJson(const std::vector <std::string> &evicted={}) const
	{
		constexpr uint64_t MAX_SNAPSHOT_BYTES=256ULL*1024ULL*1024ULL;
		constexpr size_t MAX_SNAPSHOTS=8;
		std::string slots="[";
		for(const auto &snapshot : snapshots)
		{
			if(1<slots.size()) slots+=',';
			slots+="{\"name\":\""+JsonEscape(snapshot.first)+"\",\"frame\":"+std::to_string(snapshot.second.frame)+",\"bytes\":"+std::to_string(snapshot.second.state.size())+"}";
		}
		std::string evictedJson="[";
		for(const auto &name : evicted)
		{
			if(1<evictedJson.size()) evictedJson+=',';
			evictedJson+="\""+JsonEscape(name)+"\"";
		}
		return "{\"machine\":\"towns\",\"state\":\"paused\",\"running\":false,\"frame\":"+
			std::to_string(ArclVmRunner::FrameFromTownsTime(towns.state.townsTime))+",\"slots\":"+slots+"],\"used_bytes\":"+std::to_string(SnapshotBytes())+
			",\"max_bytes\":"+std::to_string(MAX_SNAPSHOT_BYTES)+",\"max_slots\":"+std::to_string(MAX_SNAPSHOTS)+",\"evicted\":"+evictedJson+"]}";
	}

	void RestoreSnapshotInput(const Snapshot &snapshot)
	{
		heldKeys=snapshot.heldKeys;
		mouseLeft=snapshot.mouseLeft;
		mouseRight=snapshot.mouseRight;
		mousePort=snapshot.mousePort;
		mouseDx=snapshot.mouseDx;
		mouseDy=snapshot.mouseDy;
		towns.SetMouseButtonState(mouseLeft,mouseRight);
		if(0<=mousePort) towns.SetMouseMotion(mousePort,mouseDx,mouseDy);
		for(unsigned int port=0; port<2; ++port)
		{
			joypads[port]=snapshot.joypads[port];
			ApplyGamePad(port);
		}
	}

	std::string SnapshotJson(const Value &args)
	{
		constexpr uint64_t MAX_SNAPSHOT_BYTES=256ULL*1024ULL*1024ULL;
		constexpr size_t MAX_SNAPSHOTS=8;
		running=false;
		auto action=ArgString(args,"action");
		if("create"==action) action="save";
		if("restore"==action) action="load";
		if("list"==action) return SnapshotSummaryJson();
		if("save"!=action && "load"!=action && "delete"!=action) return Fail("bad_argument","action must be save, load, delete or list (create and restore are aliases of save and load)");
		// slot and snapshot_name are aliases of name.
		const auto name=ArgString(args,HasArg(args,"name") ? "name" : HasArg(args,"slot") ? "slot" : "snapshot_name");
		if(name.empty() || 64<name.size() || name.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_.-")!=std::string::npos)
		{
			return Fail("bad_argument","name must be 1-64 characters of A-Z, a-z, 0-9, _, . and -");
		}
		if("delete"==action)
		{
			if(snapshots.end()==snapshots.find(name)) return Fail("not_found","no snapshot named "+name);
			snapshots.erase(name);
			return SnapshotSummaryJson();
		}
		if("load"==action)
		{
			const auto found=snapshots.find(name);
			if(snapshots.end()==found) return Fail("not_found","no snapshot named "+name);
			if(!towns.LoadStateMem(found->second.state)) return Fail("internal","the snapshot could not be loaded");
			RestoreSnapshotInput(found->second);
			towns.debugger.ClearStopFlag();
			towns.ForceRender(render,outsideWorld,window);
			return SnapshotSummaryJson();
		}

		Snapshot snapshot;
		snapshot.state=towns.SaveStateMem();
		if(snapshot.state.empty() || MAX_SNAPSHOT_BYTES<snapshot.state.size()) return Fail("limit_exceeded","the state does not fit the 256 MiB snapshot store");
		snapshot.frame=ArclVmRunner::FrameFromTownsTime(towns.state.townsTime);
		snapshot.serial=++nextSnapshotSerial;
		snapshot.heldKeys=heldKeys;
		snapshot.mouseLeft=mouseLeft;
		snapshot.mouseRight=mouseRight;
		snapshot.mousePort=mousePort;
		snapshot.mouseDx=mouseDx;
		snapshot.mouseDy=mouseDy;
		for(unsigned int port=0; port<2; ++port) snapshot.joypads[port]=joypads[port];

		std::vector <std::string> evicted;
		auto old=snapshots.find(name);
		if(snapshots.end()!=old) snapshots.erase(old);
		while(!snapshots.empty() && (MAX_SNAPSHOTS<=snapshots.size() || MAX_SNAPSHOT_BYTES-SnapshotBytes()<snapshot.state.size()))
		{
			auto victim=snapshots.begin();
			for(auto found=snapshots.begin(); found!=snapshots.end(); ++found)
			{
				if(found->second.serial<victim->second.serial) victim=found;
			}
			evicted.push_back(victim->first);
			snapshots.erase(victim);
		}
		if(MAX_SNAPSHOT_BYTES-SnapshotBytes()<snapshot.state.size()) return Fail("limit_exceeded","the state does not fit the 256 MiB snapshot store");
		snapshots[name]=std::move(snapshot);
		return SnapshotSummaryJson(evicted);
	}

	std::string ResetJson(void)
	{
		running=false;
		ClearInputJson();
		towns.Reset();
		towns.ForceRender(render,outsideWorld,window);
		return StatusJson();
	}

	static bool IsMacroStepTool(const std::string &tool)
	{
		return "arcl_key"==tool || "arcl_type"==tool || "arcl_mouse"==tool || "arcl_joypad"==tool || "arcl_clear_input"==tool ||
		       "arcl_run"==tool || "arcl_screenshot"==tool || "arcl_console_read"==tool || "arcl_input_state"==tool;
	}

	/*! Frames a step will advance at most (for the up-front limit check). */
	static uint64_t PlannedFrames(const std::string &tool,const Value &args)
	{
		uint64_t frames=0;
		if("arcl_run"==tool)
		{
			ArgUnsigned(args,"frames",frames);
			return frames;
		}
		if("arcl_key"==tool || "arcl_joypad"==tool || "arcl_mouse"==tool)
		{
			if("tap"!=ArgString(args,"action")) return 0;
			frames=1;
			ArgUnsigned(args,"frames",frames);
			return frames;
		}
		if("arcl_type"==tool && ARG_OK==ArgUnsigned(args,"frames",frames))
		{
			return frames*ArgString(args,"text").size();
		}
		return 0;
	}

	/*! 12.7 arcl_input_macro.  Every step is checked before any runs; a
	    step that fails while running stops the macro. */
	ArclToolResult MacroJson(const Value &args)
	{
		constexpr size_t MAX_STEPS=128;
		constexpr uint64_t MAX_TOTAL_FRAMES=36000;
		const auto *steps=args.Find("steps");
		if(nullptr==steps || !steps->IsArray()) return Fail("bad_argument","steps must be an array of {\"tool\": ..., \"args\": {...}}","\"steps_completed\":0,\"frames_used\":0,\"results\":[]");
		auto FailBefore=[&](size_t index,const char code[],const std::string &message)
		{
			return Fail(code,"step "+std::to_string(index)+": "+message,"\"steps_completed\":0,\"failed_step\":"+std::to_string(index)+",\"frames_used\":0,\"results\":[]");
		};
		if(MAX_STEPS<steps->items.size()) return FailBefore(MAX_STEPS,"limit_exceeded","a macro has at most 128 steps");

		struct Step
		{
			std::string tool;
			Value args;
		};
		std::vector <Step> plan;
		uint64_t plannedFrames=0;
		for(size_t index=0; index<steps->items.size(); ++index)
		{
			const auto &item=steps->items[index];
			if(!item.IsObject()) return FailBefore(index,"bad_argument","a step must be an object");
			Step step;
			// Canonical: {"tool": "arcl_key", "args": {...}}.  Deprecated: "name"
			// for tool, "op" shorthand without the arcl_ prefix, flat arguments.
			if(const auto *tool=item.Find("tool"); nullptr!=tool && tool->IsString()) step.tool=tool->text;
			else if(const auto *name=item.Find("name"); nullptr!=name && name->IsString()) step.tool=name->text;
			else if(const auto *op=item.Find("op"); nullptr!=op && op->IsString()) step.tool=(0==op->text.compare(0,5,"arcl_") ? op->text : "arcl_"+op->text);
			else return FailBefore(index,"bad_argument","a step needs a tool");
			const auto *nested=item.Find("args");
			if(nullptr==nested) nested=item.Find("arguments");
			if(nullptr!=nested)
			{
				if(!nested->IsObject()) return FailBefore(index,"bad_argument","args must be an object");
				step.args=*nested;
			}
			else
			{
				step.args=Value::MakeObject();
				for(const auto &member : item.members)
				{
					if("tool"!=member.first && "name"!=member.first && "op"!=member.first) step.args.members.push_back(member);
				}
			}
			if(!IsMacroStepTool(step.tool))
			{
				return FailBefore(index,"bad_argument",step.tool+" cannot be a macro step; use arcl_key, arcl_type, arcl_mouse, arcl_joypad, arcl_clear_input, arcl_run, arcl_screenshot, arcl_console_read or arcl_input_state");
			}
			if(!IsToolVisible(step.tool)) return FailBefore(index,"layer_disabled",step.tool+" is not in the selected layers");
			std::string message;
			const auto validation=ArclMcpServer::ValidateArguments(step.tool,step.args,message);
			if(ArclMcpServer::ARGS_OVER_LIMIT==validation) return FailBefore(index,"limit_exceeded",message);
			if(ArclMcpServer::ARGS_OK!=validation) return FailBefore(index,"bad_argument",message);
			if("arcl_run"==step.tool)
			{
				if(HasArg(step.args,"max_frames")) return FailBefore(index,"bad_argument","max_frames is not an ARCL argument; use frames");
				if(!ArgString(step.args,"text_match").empty() && !IsToolVisible("arcl_console_read")) return FailBefore(index,"layer_disabled","text_match needs layer l1");
				if(ArgBool(step.args,"until_break") && !IsToolVisible("arcl_breakpoint")) return FailBefore(index,"layer_disabled","until_break needs layer l2");
			}
			plannedFrames+=PlannedFrames(step.tool,step.args);
			if(MAX_TOTAL_FRAMES<plannedFrames) return FailBefore(index,"limit_exceeded","the macro would advance more than 36000 frames");
			plan.push_back(std::move(step));
		}

		ArclToolResult macro;
		std::string results;
		uint64_t framesUsed=0;
		std::string stopReason;
		for(size_t index=0; index<plan.size(); ++index)
		{
			auto stepResult=CallTool(plan[index].tool,plan[index].args);
			Value payload;
			ArclJson::Parse(stepResult.payload,payload);
			uint64_t stepFrames=0;
			if(const auto *used=payload.Find("frames_used"); nullptr!=used && used->GetUint64(stepFrames)) framesUsed+=stepFrames;
			if(!results.empty()) results+=",";
			results+=stepResult.payload;
			for(auto &image : stepResult.images) macro.images.push_back(std::move(image));
			if(IsError(stepResult.payload))
			{
				std::string code="internal",message="the step failed";
				if(const auto *error=payload.Find("error"); nullptr!=error)
				{
					if(const auto *c=error->Find("code"); nullptr!=c && c->IsString()) code=c->text;
					if(const auto *m=error->Find("message"); nullptr!=m && m->IsString()) message=m->text;
				}
				macro.payload=Fail(code.c_str(),"step "+std::to_string(index)+" ("+plan[index].tool+") failed: "+message,
					"\"steps_completed\":"+std::to_string(index)+",\"failed_step\":"+std::to_string(index)+",\"frames_used\":"+std::to_string(framesUsed)+",\"results\":["+results+"]");
				return macro;
			}
			if(const auto *reason=payload.Find("stop_reason"); nullptr!=reason && reason->IsString())
			{
				stopReason=reason->text;
				// A breakpoint hit or an unasked stop ends the timeline there.
				if("breakpoint"==stopReason || "stopped"==stopReason)
				{
					macro.payload=Ok("\"steps_completed\":"+std::to_string(index+1)+",\"frames_used\":"+std::to_string(framesUsed)+
						",\"stop_reason\":\""+stopReason+"\",\"stopped_at_step\":"+std::to_string(index)+",\"results\":["+results+"]");
					return macro;
				}
			}
		}
		macro.payload=Ok("\"steps_completed\":"+std::to_string(plan.size())+",\"frames_used\":"+std::to_string(framesUsed)+
			(stopReason.empty() ? std::string() : ",\"stop_reason\":\""+stopReason+"\"")+",\"results\":["+results+"]");
		return macro;
	}

	/*! The tool dispatcher (also used by macro steps). */
	ArclToolResult CallTool(const std::string &name,const Value &args)
	{
		if("arcl_status"==name) return StatusJson();
		if("arcl_video"==name) return VideoJson();
		if("arcl_palette"==name) return PaletteJson(args);
		if("arcl_irq"==name) return IrqJson();
		if("arcl_dma"==name) return DmaJson();
		if("arcl_sprites"==name) return SpritesJson(args);
		if("arcl_vram"==name) return VramJson(args);
		if("towns_ym2612"==name) return Ym2612Json();
		if("towns_rf5c68"==name) return Rf5c68Json();
		if("arcl_registers"==name) return RegistersJson();
		if("arcl_write_registers"==name) return WriteRegistersJson(args);
		if("arcl_read_mem"==name) return ReadMemoryJson(args);
		if("arcl_write_mem"==name) return WriteMemoryJson(args);
		if("arcl_disasm"==name) return DisasmJson(args);
		if("arcl_stack"==name) return StackJson(args);
		if("arcl_breakpoint"==name) return BreakpointJson(args);
		if("arcl_step"==name) return StepJson();
		if("arcl_console_read"==name) return ConsoleReadJson(args);
		if("arcl_command"==name) return CommandJson(args);
		if("arcl_host_dir"==name) return HostDirJson();
		if("arcl_mount"==name) return MountJson(args);
		if("arcl_audio_record"==name) return AudioRecordJson(args);
		if("arcl_pause"==name) return PauseJson();
		if("arcl_resume"==name) return ResumeJson();
		if("arcl_screenshot"==name) return ScreenshotJson(args);
		if("arcl_key"==name) return KeyJson(args);
		if("arcl_mouse"==name) return MouseJson(args);
		if("arcl_joypad"==name) return JoypadJson(args);
		if("arcl_type"==name) return TypeJson(args);
		if("arcl_input_state"==name) return InputStateJson();
		if("arcl_clear_input"==name) return ClearInputJson();
		if("arcl_save_state"==name) return StateJson(args,false);
		if("arcl_load_state"==name) return StateJson(args,true);
		if("arcl_snapshot"==name) return SnapshotJson(args);
		if("arcl_rewind"==name) return RewindJson(args);
		if("arcl_speed"==name) return SpeedJson(args);
		if("arcl_reset"==name) return ResetJson();
		if("arcl_input_macro"==name) return MacroJson(args);
		if("arcl_run"==name)
		{
			if(HasArg(args,"max_frames")) return Fail("bad_argument","max_frames is not an ARCL argument; use frames");
			uint64_t frames=0;
			if(ARG_OK!=ArgUnsigned(args,"frames",frames) || 0==frames || MAX_CALL_FRAMES<frames) return FailFrames(frames);
			RunOptions runOptions;
			runOptions.textMatch=ArgString(args,"text_match");
			if(!runOptions.textMatch.empty() && !IsToolVisible("arcl_console_read")) return Fail("layer_disabled","text_match needs layer l1 (--mcp-layers)");
			runOptions.untilBreak=ArgBool(args,"until_break");
			if(runOptions.untilBreak && !IsToolVisible("arcl_breakpoint")) return Fail("layer_disabled","until_break needs layer l2 (--mcp-layers)");
			runOptions.ignoreVmPause=ArgBool(args,"ignore_vm_pause");
			runOptions.noRender=ArgBool(args,"no_render");
			return RunFramesJson(frames,runOptions);
		}
		return Fail("unsupported","no handler for "+name);
	}

	void ApplyGamePad(unsigned int port)
	{
		const auto &mcp=joypads[port];
		const auto &gui=(0==port ? guiJoypad : JoypadInput());
		towns.SetGamePadState(port,mcp.a||gui.a,mcp.b||gui.b,mcp.left||gui.left,mcp.right||gui.right,mcp.up||gui.up,mcp.down||gui.down,mcp.run||gui.run,mcp.pause||gui.pause,mcp.zoom||gui.zoom);
	}

	void ApplyGuiInput(void)
	{
		auto *nativeWindow=dynamic_cast <ArclNativeWindow *>(&window);
		if(nullptr==nativeWindow) return;
		const auto input=nativeWindow->CopyGuiInput();
		for(const auto key : guiKeys)
		{
			if(input.townsKeys.end()==input.townsKeys.find(key) && heldKeys.end()==heldKeys.find(key)) towns.keyboard.PushFifo(TOWNS_KEYFLAG_JIS_RELEASE,key);
		}
		for(const auto key : input.townsKeys)
		{
			if(guiKeys.end()==guiKeys.find(key) && heldKeys.end()==heldKeys.find(key)) towns.keyboard.PushFifo(TOWNS_KEYFLAG_JIS_PRESS,key);
		}
		guiKeys=input.townsKeys;
		guiJoypad.a=input.a;
		guiJoypad.b=input.b;
		guiJoypad.left=input.left;
		guiJoypad.right=input.right;
		guiJoypad.up=input.up;
		guiJoypad.down=input.down;
		guiJoypad.run=input.run;
		guiJoypad.pause=input.pause;
		guiJoypad.zoom=input.zoom;
		ApplyGamePad(0);
	}

	void PollWindow(void)
	{
		if(windowServicesOnVmThread) window.Interval();
		ApplyGuiInput();
	}
};

template <class TownsClass>
int Run(TownsClass &towns,Outside_World &outsideWorld,Outside_World::Sound &sound,Outside_World::WindowInterface &window,uint64_t frames)
{
	towns.DisableDebugger();
	ArclOptions options;
	options.frames=frames;
	ArclSession <TownsClass> session(towns,outsideWorld,sound,window,options);
	session.Start();
	auto result=session.RunFramesJson(frames);
	session.Stop();
	std::cout << "ARCL " << result << std::endl;
	return 0;
}

template <class TownsClass>
int RunInteractive(TownsClass &towns,Outside_World &outsideWorld,Outside_World::Sound &sound,Outside_World::WindowInterface &window,const ArclOptions &options)
{
	towns.DisableDebugger();
	ArclSession <TownsClass> session(towns,outsideWorld,sound,window,options);
	auto *nativeWindow=dynamic_cast <ArclNativeWindow *>(&window);
	if(nullptr==nativeWindow)
	{
		session.Start();
		session.ResumeJson();
		while(session.IsRunning()) session.AdvanceContinuous();
		session.Stop();
		if(options.profile) std::cout << "ARCL_PROFILE " << session.ProfileJson() << std::endl;
		return 0;
	}

	std::atomic <bool> guiReady=false;
	std::atomic <bool> stopGui=false;
	std::thread guiThread([&]
	{
		nativeWindow->Start();
		guiReady=true;
		auto deadline=std::chrono::steady_clock::now();
		while(!stopGui)
		{
			nativeWindow->Interval();
			deadline+=std::chrono::milliseconds(16);
			const auto now=std::chrono::steady_clock::now();
			if(deadline<now) deadline=now;
			std::this_thread::sleep_until(deadline);
		}
		nativeWindow->Stop();
	});
	while(!guiReady) std::this_thread::yield();

	session.Start(false);
	session.ResumeJson();
	while(session.IsRunning()) session.AdvanceContinuous();
	stopGui=true;
	guiThread.join();
	session.Stop(false);
	if(options.profile) std::cout << "ARCL_PROFILE " << session.ProfileJson() << std::endl;
	return 0;
}

template <class TownsClass>
int RunMcp(TownsClass &towns,Outside_World &outsideWorld,Outside_World::Sound &sound,Outside_World::WindowInterface &window,const ArclOptions &options,FILE *mcpOutput)
{
	if(options.mcpLayers.end()!=options.mcpLayers.find("l2")) towns.EnableDebugger();
	else towns.DisableDebugger();
	ArclSession <TownsClass> session(towns,outsideWorld,sound,window,options);
	auto *nativeWindow=dynamic_cast <ArclNativeWindow *>(&window);
	std::atomic <bool> guiReady=false;
	std::atomic <bool> stopGui=false;
	std::thread guiThread;
	if(nullptr!=nativeWindow)
	{
		guiThread=std::thread([&]
		{
			nativeWindow->Start();
			guiReady=true;
			auto deadline=std::chrono::steady_clock::now();
			while(!stopGui)
			{
				nativeWindow->Interval();
				deadline+=std::chrono::milliseconds(16);
				const auto now=std::chrono::steady_clock::now();
				if(deadline<now) deadline=now;
				std::this_thread::sleep_until(deadline);
			}
			nativeWindow->Stop();
		});
		while(!guiReady) std::this_thread::yield();
		session.Start(false);
	}
	else
	{
		session.Start();
	}

	std::mutex queueLock;
	std::deque <std::string> requestQueue;
	std::atomic <bool> inputClosed=false;
	std::thread inputThread([&]
	{
		std::string line;
		while(std::getline(std::cin,line))
		{
			std::lock_guard <std::mutex> lock(queueLock);
			requestQueue.push_back(line);
		}
		inputClosed=true;
	});

	ArclMcpServer server([&](const std::string &name,const ArclJson::Value &arguments)
	{
		return session.CallTool(name,arguments);
	},[&](const std::string &name)
	{
		return session.IsToolVisible(name);
	},[&]()
	{
		return session.Common();
	});
	for(;;)
	{
		std::string request;
		{
			std::lock_guard <std::mutex> lock(queueLock);
			if(!requestQueue.empty())
			{
				request=std::move(requestQueue.front());
				requestQueue.pop_front();
			}
		}
		if(!request.empty())
		{
			auto response=server.HandleLine(request);
			if(response.has_value())
			{
				std::fputs((response.value()+"\n").c_str(),mcpOutput);
				std::fflush(mcpOutput);
			}
		}
		else if(inputClosed)
		{
			break;
		}
		if(session.IsRunning())
		{
			session.AdvanceContinuous();
		}
		else
		{
			session.PollWindow();
			std::this_thread::sleep_for(std::chrono::milliseconds(8));
		}
	}
	inputThread.join();
	session.Stop(nullptr==nativeWindow);
	if(nullptr!=nativeWindow)
	{
		stopGui=true;
		guiThread.join();
	}
	return 0;
}

FILE *OpenMcpOutput(void)
{
	// The legacy core uses both C++ iostreams and C stdout.  Duplicate the
	// original stdout pipe for JSON-RPC first, then redirect its public C/C++
	// stdout streams to stderr so a core diagnostic cannot corrupt a response.
	std::cout.rdbuf(std::cerr.rdbuf());
#ifdef _WIN32
	const auto mcpDescriptor=_dup(_fileno(stdout));
	if(0>mcpDescriptor || 0!=_dup2(_fileno(stderr),_fileno(stdout)))
	{
		if(0<=mcpDescriptor)
		{
			_close(mcpDescriptor);
		}
		return nullptr;
	}
	auto mcpOutput=_fdopen(mcpDescriptor,"w");
	if(nullptr==mcpOutput)
	{
		_close(mcpDescriptor);
		return nullptr;
	}
	return mcpOutput;
#else
	// Same on POSIX: a core printf (e.g. the PNG codec's diagnostics) must not
	// reach the JSON-RPC stream.
	std::fflush(stdout);
	const auto mcpDescriptor=dup(fileno(stdout));
	if(0>mcpDescriptor || 0>dup2(fileno(stderr),fileno(stdout)))
	{
		if(0<=mcpDescriptor)
		{
			close(mcpDescriptor);
		}
		return nullptr;
	}
	auto mcpOutput=fdopen(mcpDescriptor,"w");
	if(nullptr==mcpOutput)
	{
		close(mcpDescriptor);
		return nullptr;
	}
	return mcpOutput;
#endif
}

void CloseMcpOutput(FILE *mcpOutput)
{
	if(nullptr!=mcpOutput)
	{
		std::fclose(mcpOutput);
	}
}
}

int main(int ac,char *av[])
{
	if(sizeof(void *)<8 || sizeof(long long int)<8)
	{
		std::cerr << "arcl_windows_fmtowns requires a 64-bit build." << std::endl;
		return 1;
	}

	ArclOptions options;
	const auto executableDirectory=ExecutableDirectory(av[0]);
	options.outputDirectory=executableDirectory/"arcl-output";
	options.stateDirectory=executableDirectory/"arcl-state";
	std::vector <char *> townsArgv;
	auto parseResult=ParseOptions(ac,av,options,townsArgv);
	if(PARSE_OK!=parseResult)
	{
		return (PARSE_HELP==parseResult ? 0 : 1);
	}
	FILE *mcpOutput=nullptr;
	if(options.mcp && nullptr==(mcpOutput=OpenMcpOutput()))
	{
		std::cerr << "Cannot reserve stdout for MCP JSON-RPC." << std::endl;
		return 1;
	}

	TownsARGV argv;
	if(true!=argv.AnalyzeCommandParameter(static_cast<int>(townsArgv.size()),townsArgv.data()))
	{
		return 1;
	}

	std::unique_ptr <ArclCaptureHost> outsideWorld;
	if(true==options.noWindow)
	{
		outsideWorld=std::make_unique <ArclCaptureHost>();
	}
	else
	{
		outsideWorld=std::make_unique <ArclWindowedHost>();
	}
	std::unique_ptr <Outside_World::Sound,OutsideWorldSoundDeleter> sound(
		outsideWorld->CreateSound(),OutsideWorldSoundDeleter {outsideWorld.get()});
	std::unique_ptr <Outside_World::WindowInterface,OutsideWorldWindowDeleter> window(
		outsideWorld->CreateWindowInterface(),OutsideWorldWindowDeleter {outsideWorld.get()});

	if(i486DXCommon::HIGH_FIDELITY==argv.CPUFidelityLevel)
	{
		static FMTownsTemplate <i486DXHighFidelity> towns;
		if(true!=FMTownsCommon::Setup(towns,outsideWorld.get(),window.get(),argv))
		{
			return 1;
		}
		if(options.mcp)
		{
			const auto result=RunMcp(towns,*outsideWorld,*sound,*window,options,mcpOutput);
			CloseMcpOutput(mcpOutput);
			return result;
		}
		return (!options.noWindow && !options.framesSpecified ? RunInteractive(towns,*outsideWorld,*sound,*window,options) : Run(towns,*outsideWorld,*sound,*window,options.frames));
	}

	static FMTownsTemplate <i486DXDefaultFidelity> towns;
	if(true!=FMTownsCommon::Setup(towns,outsideWorld.get(),window.get(),argv))
	{
		return 1;
	}
	if(options.mcp)
	{
		const auto result=RunMcp(towns,*outsideWorld,*sound,*window,options,mcpOutput);
		CloseMcpOutput(mcpOutput);
		return result;
	}
	return (!options.noWindow && !options.framesSpecified ? RunInteractive(towns,*outsideWorld,*sound,*window,options) : Run(towns,*outsideWorld,*sound,*window,options.frames));
}
