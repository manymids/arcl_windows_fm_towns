#include <exception>
#include <map>
#include <mutex>

#include "arcl_mcp_server.h"

namespace
{
struct ToolDefinition
{
	const char *name;
	const char *json;
};

// Descriptions follow spec 7.5: family, category and layer, then the OTA use.
// Argument schemas show only the v0.6 (canonical) forms; deprecated aliases
// that the handlers still accept are listed in readme.md.
const ToolDefinition TOOLS[]=
{
	{"arcl_status",R"JSON({"name":"arcl_status","description":"Common (arcl) Control. Returns machine, frame, state, ARCL spec version, server, layers, fps, screen size and features without advancing virtual time.","inputSchema":{"type":"object","properties":{}}})JSON"},
	{"arcl_run",R"JSON({"name":"arcl_run","description":"Common (arcl) Control. Advances the paused machine by exactly frames virtual frames (60 per second) and returns paused with frames_used and stop_reason (frames, text_match, breakpoint, stopped). text_match (L1) stops on console text that appears after the call; until_break (L2) stops on a breakpoint or watchpoint hit and is off unless given. ignore_vm_pause ignores the FreeTOWNSOS/Tsugaru VM pause request; no_render is a diagnostic that skips composing the framebuffer.","inputSchema":{"type":"object","properties":{"frames":{"type":"integer","minimum":1,"maximum":36000},"text_match":{"type":"string"},"until_break":{"type":"boolean"},"ignore_vm_pause":{"type":"boolean"},"no_render":{"type":"boolean"}},"required":["frames"]}})JSON"},
	{"arcl_pause",R"JSON({"name":"arcl_pause","description":"Common (arcl) Control. Pauses continuous emulation started by arcl_resume.","inputSchema":{"type":"object","properties":{}}})JSON"},
	{"arcl_resume",R"JSON({"name":"arcl_resume","description":"Common (arcl) Control. Starts continuous real-time emulation; it stops at arcl_pause, power off, or a breakpoint or watchpoint hit (the machine then stays paused and arcl_status and arcl_pause carry the hit as break).","inputSchema":{"type":"object","properties":{}}})JSON"},
	{"arcl_reset",R"JSON({"name":"arcl_reset","description":"Common (arcl) Control. Releases ARCL input and resets the machine; the virtual timeline (frame) continues.","inputSchema":{"type":"object","properties":{}}})JSON"},
	{"arcl_save_state",R"JSON({"name":"arcl_save_state","description":"Common (arcl) Control. Saves the machine state to a named slot ([A-Za-z0-9_-]{1,64}, a file in the state folder that survives the process; same name overwrites) or to a path inside an allow root. Give slot or path. Returns paused with slot and path.","inputSchema":{"type":"object","properties":{"slot":{"type":"string"},"path":{"type":"string"}}}})JSON"},
	{"arcl_load_state",R"JSON({"name":"arcl_load_state","description":"Common (arcl) Control. Loads a state saved by arcl_save_state from a named slot or a path inside an allow root; frame, screen and the input that was held are restored. Give slot or path. Returns paused.","inputSchema":{"type":"object","properties":{"slot":{"type":"string"},"path":{"type":"string"}}}})JSON"},
	{"arcl_snapshot",R"JSON({"name":"arcl_snapshot","description":"Common (arcl) L4 Control. Saves, loads, deletes, or lists bounded in-memory experiment snapshots by name (slot is an alias, as create and restore are of save and load); a load restores the virtual timeline and screen.","inputSchema":{"type":"object","properties":{"action":{"type":"string","enum":["save","load","delete","list","create","restore"]},"name":{"type":"string"},"slot":{"type":"string"}},"required":["action"]}})JSON"},
	{"arcl_rewind",R"JSON({"name":"arcl_rewind","description":"Common (arcl) L4 Control. Lists, checkpoints, clears, or rewinds the bounded in-memory execution history (checkpoints are manual).","inputSchema":{"type":"object","properties":{"action":{"type":"string","enum":["list","checkpoint","rewind","clear"]},"steps":{"type":"integer","minimum":1,"maximum":8}},"required":["action"]}})JSON"},
	{"arcl_speed",R"JSON({"name":"arcl_speed","description":"Common (arcl) L4 Control. Gets or sets continuous-resume host pacing as a real-time percentage without changing virtual frame semantics.","inputSchema":{"type":"object","properties":{"percent":{"type":"integer","minimum":1,"maximum":1000}}}})JSON"},
	{"arcl_video",R"JSON({"name":"arcl_video","description":"Common (arcl) L3 Observation. Returns decoded TOWNS CRTC mode, visible pages, display geometry, and VRAM layout without advancing virtual time.","inputSchema":{"type":"object","properties":{}}})JSON"},
	{"arcl_palette",R"JSON({"name":"arcl_palette","description":"Common (arcl) L3 Observation. Returns decoded active, 16-colour, or 256-colour CRTC RGB palette entries without advancing virtual time.","inputSchema":{"type":"object","properties":{"format":{"type":"string","enum":["active","16","256"]},"page":{"type":"integer","minimum":0,"maximum":1}}}})JSON"},
	{"arcl_irq",R"JSON({"name":"arcl_irq","description":"Common (arcl) L3 Observation. Returns decoded master/slave PIC request, in-service, mask, and vector state without advancing virtual time.","inputSchema":{"type":"object","properties":{}}})JSON"},
	{"arcl_dma",R"JSON({"name":"arcl_dma","description":"Common (arcl) L3 Observation. Returns decoded TOWNS primary DMA controller and all channel transfer state without advancing virtual time.","inputSchema":{"type":"object","properties":{}}})JSON"},
	{"arcl_sprites",R"JSON({"name":"arcl_sprites","description":"Common (arcl) L3 Observation. Returns bounded decoded TOWNS sprite attributes without advancing virtual time.","inputSchema":{"type":"object","properties":{"start":{"type":"integer","minimum":0,"maximum":1023},"count":{"type":"integer","minimum":1,"maximum":128}}}})JSON"},
	{"arcl_vram",R"JSON({"name":"arcl_vram","description":"Common (arcl) L3 Observation. Reads a bounded raw linear TOWNS VRAM range as data (lower-case hex) without advancing virtual time; offset is an integer or a 0x/$/h hex string. Use arcl_video for decoded page layout.","inputSchema":{"type":"object","properties":{"offset":{"type":["integer","string"]},"length":{"type":"integer","minimum":1,"maximum":4096}},"required":["offset","length"]}})JSON"},
	{"towns_ym2612",R"JSON({"name":"towns_ym2612","description":"Machine-specific (towns) L3 Observation. Returns decoded YM2612 channel, key, pitch, pan, modulation, and timer state without advancing virtual time.","inputSchema":{"type":"object","properties":{}}})JSON"},
	{"towns_rf5c68",R"JSON({"name":"towns_rf5c68","description":"Machine-specific (towns) L3 Observation. Returns decoded RF5C68 PCM channel, pitch, pan, envelope, loop, and IRQ state without advancing virtual time.","inputSchema":{"type":"object","properties":{}}})JSON"},
	{"arcl_screenshot",R"JSON({"name":"arcl_screenshot","description":"Common (arcl) L0 Observation. Returns the composed screen as an MCP PNG image block (inline, default true), cropped by x,y,w,h and scaled by an integer nearest-neighbour scale, with an optional grid (a line every grid source dots; true = grid_size, default 8); path saves the PNG under the output folder. Works right after a state load.","inputSchema":{"type":"object","properties":{"x":{"type":"integer","minimum":0},"y":{"type":"integer","minimum":0},"w":{"type":"integer","minimum":1},"h":{"type":"integer","minimum":1},"scale":{"type":"integer","minimum":1},"grid":{"type":["integer","boolean"],"minimum":0},"grid_size":{"type":"integer","minimum":1},"path":{"type":"string"},"inline":{"type":"boolean"}}}})JSON"},
	{"arcl_key",R"JSON({"name":"arcl_key","description":"Common (arcl) L0 Action. Presses, releases, or taps a key; names are case-insensitive (a-z, 0-9, return, space, escape, backspace, tab, shift, ctrl, up, down, left, right, home, insert, delete, f1-f10, symbols, and TOWNS keys such as kana, kanji, pf11-pf20). tap holds the key for exactly frames frames (default 1), then releases it, and returns frames_used.","inputSchema":{"type":"object","properties":{"key":{"type":"string"},"action":{"type":"string","enum":["press","release","tap"]},"frames":{"type":"integer","minimum":1,"maximum":36000}},"required":["key","action"]}})JSON"},
	{"arcl_type",R"JSON({"name":"arcl_type","description":"Common (arcl) L0 Action. Types ASCII text through the TOWNS keyboard. Without frames the keys are queued at once and what does not fit the 32-byte keyboard FIFO is dropped; with frames, time advances that many frames after each character. Returns typed and dropped counts.","inputSchema":{"type":"object","properties":{"text":{"type":"string"},"frames":{"type":"integer","minimum":1,"maximum":36000}},"required":["text"]}})JSON"},
	{"arcl_mouse",R"JSON({"name":"arcl_mouse","description":"Common (arcl) L0 Action. Mouse on the first mouse port: move applies relative dx,dy without advancing time; press/release change a button (left or right); tap holds the button for frames frames (default 1) and returns frames_used.","inputSchema":{"type":"object","properties":{"action":{"type":"string","enum":["move","press","release","tap"]},"dx":{"type":"integer","minimum":-32767,"maximum":32767},"dy":{"type":"integer","minimum":-32767,"maximum":32767},"button":{"type":"string","enum":["left","right"]},"frames":{"type":"integer","minimum":1,"maximum":36000}}}})JSON"},
	{"arcl_joypad",R"JSON({"name":"arcl_joypad","description":"Common (arcl) L0 Action. Presses, releases, or taps a game-pad button on port 0 or 1 (0-based, default 0). Buttons: up, down, left, right, a, b, run, pause, zoom (start = run, select = pause). tap holds for exactly frames frames (default 1) and returns frames_used.","inputSchema":{"type":"object","properties":{"port":{"type":"integer","minimum":0,"maximum":1},"button":{"type":"string"},"action":{"type":"string","enum":["press","release","tap"]},"frames":{"type":"integer","minimum":1,"maximum":36000}}}})JSON"},
	{"arcl_input_macro",R"JSON({"name":"arcl_input_macro","description":"Common (arcl) L0 Action. Runs a timeline of up to 128 steps (36000 frames in all), each {\"tool\": \"arcl_key\", \"args\": {...}} with args as the single tool takes them. Step tools: arcl_key, arcl_type, arcl_mouse, arcl_joypad, arcl_clear_input, arcl_run, arcl_screenshot, arcl_console_read, arcl_input_state. All steps are checked before any runs. Returns steps_completed, frames_used, results, and failed_step with error on failure.","inputSchema":{"type":"object","properties":{"steps":{"type":"array","items":{"type":"object","properties":{"tool":{"type":"string"},"args":{"type":"object"}},"required":["tool"]}}},"required":["steps"]}})JSON"},
	{"arcl_input_state",R"JSON({"name":"arcl_input_state","description":"Common (arcl) L0 Observation. Returns ARCL-held input: keys (canonical lower-case names), joypad (held buttons per port), and mouse.","inputSchema":{"type":"object","properties":{}}})JSON"},
	{"arcl_clear_input",R"JSON({"name":"arcl_clear_input","description":"Common (arcl) L0 Action. Releases all ARCL-held keys, buttons and mouse state.","inputSchema":{"type":"object","properties":{}}})JSON"},
	{"arcl_audio_record",R"JSON({"name":"arcl_audio_record","description":"Common (arcl) L0 Observation. Advances the machine by frames frames while capturing generated 44.1kHz stereo PCM; returns frames_used, peak, rms, silent, first_sound_sample, rate, samples, and path when saved as WAV.","inputSchema":{"type":"object","properties":{"frames":{"type":"integer","minimum":1,"maximum":3600},"path":{"type":"string"}},"required":["frames"]}})JSON"},
	{"arcl_console_read",R"JSON({"name":"arcl_console_read","description":"Common (arcl) L1 Observation. Returns the UTF-8 text captured from the TOWNS host-console bridge as lines, without advancing virtual time; clear empties the buffer after reading.","inputSchema":{"type":"object","properties":{"clear":{"type":"boolean"}}}})JSON"},
	{"arcl_command",R"JSON({"name":"arcl_command","description":"Common (arcl) L1 Action. Queues a shell command through the keyboard and the FreeTOWNSOS console channel, then advances frames frames (default 60) or until text_match appears; returns the console lines.","inputSchema":{"type":"object","properties":{"text":{"type":"string"},"frames":{"type":"integer","minimum":0,"maximum":36000},"text_match":{"type":"string"}},"required":["text"]}})JSON"},
	{"arcl_host_dir",R"JSON({"name":"arcl_host_dir","description":"Common (arcl) L1 Observation. Lists configured TOWNS shared directories that are inside an ARCL allow root.","inputSchema":{"type":"object","properties":{}}})JSON"},
	{"arcl_mount",R"JSON({"name":"arcl_mount","description":"Common (arcl) L1 Action. Mounts or ejects a floppy or internal CD image from an ARCL allow root; returns paused.","inputSchema":{"type":"object","properties":{"kind":{"type":"string","enum":["floppy","cd"]},"action":{"type":"string","enum":["mount","eject"]},"drive":{"type":"integer","minimum":0,"maximum":3},"path":{"type":"string"}},"required":["kind","action"]}})JSON"},
	{"arcl_registers",R"JSON({"name":"arcl_registers","description":"Common (arcl) L2 Observation. Returns the current i486 CPU registers as 0x lower-case hex strings without advancing virtual time.","inputSchema":{"type":"object","properties":{}}})JSON"},
	{"arcl_write_registers",R"JSON({"name":"arcl_write_registers","description":"Common (arcl) L2 Action. Selectively writes general i486 registers; values are integers or hex strings with a 0x, $ or h marker.","inputSchema":{"type":"object","properties":{"eax":{"type":["integer","string"]},"ebx":{"type":["integer","string"]},"ecx":{"type":["integer","string"]},"edx":{"type":["integer","string"]},"esi":{"type":["integer","string"]},"edi":{"type":["integer","string"]},"ebp":{"type":["integer","string"]},"esp":{"type":["integer","string"]},"eip":{"type":["integer","string"]},"eflags":{"type":["integer","string"]}}}})JSON"},
	{"arcl_read_mem",R"JSON({"name":"arcl_read_mem","description":"Common (arcl) L2 Observation. Reads up to 4096 bytes of physical memory as data (lower-case hex) without advancing virtual time; address is an integer or a 0x/$/h hex string.","inputSchema":{"type":"object","properties":{"address":{"type":["integer","string"]},"length":{"type":"integer","minimum":1,"maximum":4096}},"required":["address","length"]}})JSON"},
	{"arcl_write_mem",R"JSON({"name":"arcl_write_mem","description":"Common (arcl) L2 Action. Writes up to 4096 bytes of physical memory given as data (hex string); address is an integer or a 0x/$/h hex string.","inputSchema":{"type":"object","properties":{"address":{"type":["integer","string"]},"data":{"type":"string"}},"required":["address"]}})JSON"},
	{"arcl_disasm",R"JSON({"name":"arcl_disasm","description":"Common (arcl) L2 Observation. Disassembles up to 64 instructions in the current CS; address is an EIP offset (default EIP).","inputSchema":{"type":"object","properties":{"address":{"type":["integer","string"]},"count":{"type":"integer","minimum":1,"maximum":64}}}})JSON"},
	{"arcl_stack",R"JSON({"name":"arcl_stack","description":"Common (arcl) L2 Observation. Returns a bounded stack-memory window without advancing virtual time.","inputSchema":{"type":"object","properties":{"length":{"type":"integer","minimum":1,"maximum":4096}}}})JSON"},
	{"arcl_breakpoint",R"JSON({"name":"arcl_breakpoint","description":"Common (arcl) L2 Action. Adds (returns id), removes (by id), clears, or lists execution breakpoints (address = EIP offset in cs, default current CS) and physical-memory read/write/access watchpoints of length bytes. Hits stop arcl_run only with until_break.","inputSchema":{"type":"object","properties":{"action":{"type":"string","enum":["add","remove","clear","list"]},"type":{"type":"string","enum":["exec","read","write","access"]},"id":{"type":"integer","minimum":1},"address":{"type":["integer","string"]},"length":{"type":"integer","minimum":1,"maximum":4096},"cs":{"type":["integer","string"]}},"required":["action"]}})JSON"},
	{"arcl_step",R"JSON({"name":"arcl_step","description":"Common (arcl) L2 Action. Executes exactly one i486 instruction, then returns paused with the registers and stop_reason step.","inputSchema":{"type":"object","properties":{}}})JSON"},
};

const ToolDefinition *FindTool(const std::string &name)
{
	for(const auto &tool : TOOLS)
	{
		if(name==tool.name) return &tool;
	}
	return nullptr;
}

// Parsed inputSchema per tool, built once.
const ArclJson::Value *FindSchema(const std::string &name)
{
	static std::mutex lock;
	static std::map <std::string,ArclJson::Value> schemas;
	std::lock_guard <std::mutex> guard(lock);
	if(schemas.empty())
	{
		for(const auto &tool : TOOLS)
		{
			ArclJson::Value definition;
			if(ArclJson::Parse(tool.json,definition))
			{
				const auto *schema=definition.Find("inputSchema");
				schemas[tool.name]=(nullptr!=schema ? *schema : ArclJson::Value::MakeObject());
			}
		}
	}
	auto found=schemas.find(name);
	return (schemas.end()==found ? nullptr : &found->second);
}

std::string ToolListJson(const ArclMcpServer::ToolVisibility &toolVisibility)
{
	std::string json="{\"tools\":[";
	bool first=true;
	for(const auto &tool : TOOLS)
	{
		if(toolVisibility && !toolVisibility(tool.name)) continue;
		if(!first) json+=',';
		json+=tool.json;
		first=false;
	}
	return json+"]}";
}

bool MatchesType(const ArclJson::Value &value,const std::string &type)
{
	if("integer"==type)
	{
		int64_t i=0;
		return value.GetInt64(i);
	}
	if("number"==type) return value.IsNumber();
	if("string"==type) return value.IsString();
	if("boolean"==type) return value.IsBool();
	if("array"==type) return value.IsArray();
	if("object"==type) return value.IsObject();
	if("null"==type) return value.IsNull();
	return true;
}

std::string TypeText(const ArclJson::Value &typeSpec)
{
	if(typeSpec.IsString()) return typeSpec.text;
	std::string text;
	for(const auto &item : typeSpec.items)
	{
		if(!text.empty()) text+=" or ";
		text+=item.text;
	}
	return text;
}
}

const std::vector <std::string> &ArclMcpServer::SupportedProtocolVersions(void)
{
	static const std::vector <std::string> versions={"2025-06-18","2025-03-26","2024-11-05"};
	return versions;
}

ArclMcpServer::ArclMcpServer(ToolHandler toolHandler,ToolVisibility toolVisibility,CommonFields commonFields)
	: toolHandler(toolHandler),toolVisibility(toolVisibility),commonFields(commonFields)
{
}

bool ArclMcpServer::IsKnownTool(const std::string &name)
{
	return nullptr!=FindTool(name);
}

ArclMcpServer::Validation ArclMcpServer::ValidateArguments(const std::string &name,const ArclJson::Value &arguments,std::string &message)
{
	const auto *schema=FindSchema(name);
	if(nullptr==schema)
	{
		message="unknown tool "+name;
		return ARGS_WRONG_TYPE;
	}
	if(!arguments.IsObject())
	{
		message="arguments must be an object";
		return ARGS_WRONG_TYPE;
	}
	const auto *properties=schema->Find("properties");
	auto result=ARGS_OK;
	for(const auto &member : arguments.members)
	{
		const auto *property=(nullptr!=properties ? properties->Find(member.first) : nullptr);
		if(nullptr==property) continue;
		const auto *type=property->Find("type");
		if(nullptr!=type)
		{
			bool ok=false;
			if(type->IsString()) ok=MatchesType(member.second,type->text);
			for(const auto &alternative : type->items) ok=(ok || MatchesType(member.second,alternative.text));
			if(!ok)
			{
				message="argument "+member.first+" must be "+TypeText(*type);
				return ARGS_WRONG_TYPE;
			}
		}
		if(ARGS_OK!=result) continue;
		if(const auto *enumeration=property->Find("enum"); nullptr!=enumeration)
		{
			bool found=false;
			for(const auto &candidate : enumeration->items)
			{
				found=(found || (candidate.IsString() && member.second.IsString() && candidate.text==member.second.text));
			}
			if(!found)
			{
				std::string choices;
				for(const auto &candidate : enumeration->items) choices+=(choices.empty() ? "" : ", ")+candidate.text;
				message="argument "+member.first+" must be one of "+choices;
				result=ARGS_BAD_VALUE;
				continue;
			}
		}
		if(member.second.IsNumber())
		{
			const auto *minimum=property->Find("minimum");
			const auto *maximum=property->Find("maximum");
			if(nullptr!=minimum && minimum->IsNumber() && member.second.number<minimum->number)
			{
				message="argument "+member.first+" must be at least "+minimum->text;
				result=ARGS_BAD_VALUE;
			}
			else if(nullptr!=maximum && maximum->IsNumber() && member.second.number>maximum->number)
			{
				message="argument "+member.first+" must be at most "+maximum->text;
				result=("frames"==member.first ? ARGS_OVER_LIMIT : ARGS_BAD_VALUE); // 12.1
			}
		}
	}
	if(ARGS_OK!=result) return result;
	if(const auto *required=schema->Find("required"); nullptr!=required)
	{
		for(const auto &key : required->items)
		{
			if(key.IsString() && !arguments.Has(key.text))
			{
				message="missing required argument "+key.text;
				return ARGS_BAD_VALUE;
			}
		}
	}
	return ARGS_OK;
}

std::string ArclMcpServer::Error(const std::string &id,int code,const std::string &message)
{
	return "{\"jsonrpc\":\"2.0\",\"id\":"+id+",\"error\":{\"code\":"+std::to_string(code)+",\"message\":"+ArclJson::Quote(message)+"}}";
}

std::string ArclMcpServer::Result(const std::string &id,const std::string &result)
{
	return "{\"jsonrpc\":\"2.0\",\"id\":"+id+",\"result\":"+result+"}";
}

std::string ArclMcpServer::Common(void) const
{
	if(commonFields) return commonFields();
	return "\"machine\":\"towns\",\"state\":\"paused\",\"running\":false,\"frame\":0";
}

std::string ArclMcpServer::ToolErrorPayload(const char code[],const std::string &message) const
{
	return "{\"error\":{\"code\":\""+std::string(code)+"\",\"message\":"+ArclJson::Quote(message)+"},"+Common()+"}";
}

std::string ArclMcpServer::ToolResultJson(const ArclToolResult &result) const
{
	ArclJson::Value payload;
	std::string parseError;
	if(!ArclJson::Parse(result.payload,payload,&parseError) || !payload.IsObject())
	{
		ArclJson::Parse(ToolErrorPayload("internal","the tool produced an invalid reply ("+parseError+")"),payload);
	}
	// 12.2: every reply carries machine, frame, state and running.  Handlers
	// include them; this only fills a gap so a reply can never lack them.
	ArclJson::Value common;
	if(ArclJson::Parse("{"+Common()+"}",common))
	{
		for(const auto &member : common.members)
		{
			if(!payload.Has(member.first)) payload.members.push_back(member);
		}
	}
	const bool isError=payload.Has("error");
	const auto payloadJson=ArclJson::Dump(payload);
	std::string content="[";
	for(const auto &image : result.images)
	{
		content+="{\"type\":\"image\",\"mimeType\":"+ArclJson::Quote(image.mimeType)+",\"data\":"+ArclJson::Quote(image.base64)+"},";
	}
	content+="{\"type\":\"text\",\"text\":"+ArclJson::Quote(payloadJson)+"}]";
	return "{\"content\":"+content+",\"structuredContent\":"+payloadJson+",\"isError\":"+(isError ? "true" : "false")+"}";
}

std::string ArclMcpServer::ToolCall(const ArclJson::Value &params,const std::string &id) const
{
	if(!params.IsObject()) return Error(id,-32602,"tools/call needs params with a tool name.");
	const auto *name=params.Find("name");
	if(nullptr==name || !name->IsString()) return Error(id,-32602,"tools/call needs a string name.");
	if(!IsKnownTool(name->text) || (toolVisibility && !toolVisibility(name->text)))
	{
		return Error(id,-32602,"Unknown tool or tool not exposed in the selected layers: "+name->text);
	}
	ArclJson::Value arguments=ArclJson::Value::MakeObject();
	if(const auto *given=params.Find("arguments"); nullptr!=given && !given->IsNull())
	{
		if(!given->IsObject()) return Error(id,-32602,"arguments must be an object.");
		arguments=*given;
	}
	std::string message;
	const auto validation=ValidateArguments(name->text,arguments,message);
	if(ARGS_WRONG_TYPE==validation) return Error(id,-32602,"Invalid arguments for "+name->text+": "+message);
	if(ARGS_OVER_LIMIT==validation) return Result(id,ToolResultJson(ToolErrorPayload("limit_exceeded",message)));
	if(ARGS_BAD_VALUE==validation) return Result(id,ToolResultJson(ToolErrorPayload("bad_argument",message)));
	if(!toolHandler)
	{
		return Result(id,ToolResultJson("{"+Common()+"}"));
	}
	try
	{
		return Result(id,ToolResultJson(toolHandler(name->text,arguments)));
	}
	catch(const std::exception &e)
	{
		// e.g. std::filesystem given a name it cannot convert.  Report it: the
		// machine must not go down with one bad argument.
		return Result(id,ToolResultJson(ToolErrorPayload("internal",name->text+" failed: "+e.what())));
	}
}

std::optional <std::string> ArclMcpServer::HandleLine(const std::string &line) const
{
	ArclJson::Value request;
	std::string parseError;
	if(!ArclJson::Parse(line,request,&parseError))
	{
		return Error("null",-32700,"Parse error: "+parseError);
	}
	if(request.IsArray())
	{
		return Error("null",-32600,"Batch requests are not supported.");
	}
	if(!request.IsObject())
	{
		return Error("null",-32600,"A request must be a JSON object.");
	}
	const auto *idValue=request.Find("id");
	std::string id="null";
	if(nullptr!=idValue)
	{
		if(!idValue->IsString() && !idValue->IsNumber() && !idValue->IsNull())
		{
			return Error("null",-32600,"id must be a string or a number.");
		}
		id=ArclJson::Dump(*idValue);
	}
	const auto *jsonrpc=request.Find("jsonrpc");
	if(nullptr!=jsonrpc && (!jsonrpc->IsString() || "2.0"!=jsonrpc->text))
	{
		return Error(id,-32600,"jsonrpc must be \"2.0\".");
	}
	const auto *method=request.Find("method");
	if(nullptr==method || !method->IsString())
	{
		if(nullptr==idValue && nullptr==method && (request.Has("result") || request.Has("error")))
		{
			return {};   // a response from the client; nothing to answer
		}
		return Error(id,-32600,"Request has no string method.");
	}
	// Notifications (no id) never get a reply, whatever the method.
	if(nullptr==idValue) return {};

	ArclJson::Value params=ArclJson::Value::MakeObject();
	if(const auto *given=request.Find("params"); nullptr!=given)
	{
		if(!given->IsObject() && !given->IsArray()) return Error(id,-32602,"params must be an object or an array.");
		params=*given;
	}

	if("ping"==method->text)
	{
		return Result(id,"{}");
	}
	if("initialize"==method->text)
	{
		const auto &versions=SupportedProtocolVersions();
		auto version=versions.front();
		if(const auto *requested=params.Find("protocolVersion"); nullptr!=requested && requested->IsString())
		{
			for(const auto &supported : versions)
			{
				if(supported==requested->text) version=supported;
			}
		}
		const std::string instructions=
			"ARCL server for machine \"towns\" (FM TOWNS on the Tsugaru core), ARCL common spec " ARCL_SPEC_VERSION ". "
			"The machine starts paused and virtual time moves only when a tool advances it (arcl_run, a tap, arcl_audio_record, a macro); one frame is 1/60 s. "
			"OTA loop: observe with arcl_screenshot, arcl_status and arcl_console_read; think; act with arcl_key, arcl_type, arcl_mouse, arcl_joypad or arcl_input_macro; then advance with arcl_run and observe again. "
			"Tool errors come back with isError true and {error:{code,message}} plus machine, frame, state and running. "
			"Machine-specific tools start with towns_.";
		return Result(id,"{\"protocolVersion\":"+ArclJson::Quote(version)+",\"capabilities\":{\"tools\":{}},\"serverInfo\":{\"name\":\"" ARCL_SERVER_NAME "\",\"version\":\"" ARCL_SERVER_VERSION "\"},\"instructions\":"+ArclJson::Quote(instructions)+"}");
	}
	if("tools/list"==method->text)
	{
		return Result(id,ToolListJson(toolVisibility));
	}
	if("tools/call"==method->text)
	{
		return ToolCall(params,id);
	}
	return Error(id,-32601,"Method not found: "+method->text);
}
