#include <cstdlib>
#include <iostream>

#include "arcl_mcp_server.h"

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

bool Contains(const std::optional <std::string> &reply,const char text[])
{
	return reply.has_value() && std::string::npos!=reply->find(text);
}

ArclJson::Value ParseReply(const std::optional <std::string> &reply)
{
	ArclJson::Value value;
	Check(reply.has_value() && ArclJson::Parse(*reply,value),"every reply must be valid JSON.");
	return value;
}

int ErrorCode(const std::optional <std::string> &reply)
{
	const auto value=ParseReply(reply);
	const auto *error=value.Find("error");
	int64_t code=0;
	if(nullptr==error || nullptr==error->Find("code") || !error->Find("code")->GetInt64(code)) return 0;
	return static_cast<int>(code);
}
}

int main(void)
{
	ArclMcpServer server;
	auto initialize=server.HandleLine("{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\"}");
	Check(Contains(initialize,"protocolVersion"),"initialize must return MCP capabilities.");
	Check(Contains(initialize,"\"protocolVersion\":\"2025-06-18\""),"initialize without a version must return the newest supported version.");
	Check(Contains(initialize,"\\\"towns\\\""),"initialize instructions must name the machine.");
	auto negotiated=server.HandleLine(R"({"jsonrpc":"2.0","id":2,"method":"initialize","params":{"protocolVersion":"2024-11-05"}})");
	Check(Contains(negotiated,"\"protocolVersion\":\"2024-11-05\""),"initialize must return a supported client version.");
	auto unknownVersion=server.HandleLine(R"({"jsonrpc":"2.0","id":2,"method":"initialize","params":{"protocolVersion":"1999-01-01"}})");
	Check(Contains(unknownVersion,"\"protocolVersion\":\"2025-06-18\""),"initialize must fall back to the newest supported version.");

	auto list=server.HandleLine("{\"jsonrpc\":\"2.0\",\"id\":\"list\",\"method\":\"tools/list\"}");
	Check(Contains(list,"\"id\":\"list\""),"a string id must be echoed.");
	Check(Contains(list,"arcl_status"),"tools/list must expose implemented tools.");
	Check(Contains(list,"arcl_save_state") && Contains(list,"arcl_reset"),"tools/list must expose all Control tools.");
	Check(Contains(list,"arcl_input_macro"),"tools/list must expose input macros.");
	Check(Contains(list,"arcl_joypad") && Contains(list,"arcl_pause"),"tools/list must expose recent input and control tools.");
	Check(Contains(list,"arcl_audio_record"),"tools/list must expose the L0 audio capture tool.");
	Check(Contains(list,"arcl_snapshot"),"tools/list must expose the L4 snapshot tool when visible.");
	Check(Contains(list,"arcl_rewind") && Contains(list,"arcl_speed"),"tools/list must expose the L4 rewind and speed tools when visible.");
	Check(Contains(list,"arcl_video") && Contains(list,"arcl_palette") && Contains(list,"arcl_irq") && Contains(list,"arcl_dma") && Contains(list,"arcl_sprites") && Contains(list,"arcl_vram"),"tools/list must expose the L3 tools when visible.");
	Check(Contains(list,"towns_ym2612") && Contains(list,"towns_rf5c68"),"tools/list must expose the TOWNS L3 audio tools when visible.");
	Check(Contains(list,"arcl_console_read") && Contains(list,"arcl_command") && Contains(list,"arcl_host_dir") && Contains(list,"arcl_mount"),"tools/list must expose L1 console and media tools when visible.");
	Check(Contains(list,"arcl_registers") && Contains(list,"arcl_read_mem") && Contains(list,"arcl_breakpoint") && Contains(list,"arcl_step"),"tools/list must expose implemented L2 tools when visible.");
	Check(std::string::npos==list->find('\n'),"stdio JSON-RPC responses must stay on one line.");
	Check(!Contains(list,"max_frames"),"tools/list must not advertise forbidden aliases.");
	{
		const auto value=ParseReply(list);
		const auto *tools=value.Find("result")->Find("tools");
		for(const auto &tool : tools->items)
		{
			const auto &name=tool.Find("name")->text;
			const auto &description=tool.Find("description")->text;
			const std::string want=(0==name.compare(0,5,"arcl_") ? "Common (arcl)" : "Machine-specific (towns)");
			Check(0==description.compare(0,want.size(),want),"descriptions must start with the 7.5 family prefix.");
		}
	}

	ArclMcpServer controlOnly({},[](const std::string &name)
	{
		return "arcl_status"==name || "arcl_run"==name || "arcl_pause"==name || "arcl_resume"==name ||
			"arcl_reset"==name || "arcl_save_state"==name || "arcl_load_state"==name;
	});
	auto controlList=controlOnly.HandleLine("{\"jsonrpc\":\"2.0\",\"id\":\"control\",\"method\":\"tools/list\"}");
	Check(Contains(controlList,"arcl_status") && !Contains(controlList,"arcl_screenshot") && !Contains(controlList,"arcl_console_read") && !Contains(controlList,"arcl_registers") && !Contains(controlList,"arcl_snapshot"),"tool visibility must filter non-selected layers.");
	auto hiddenTool=controlOnly.HandleLine("{\"jsonrpc\":\"2.0\",\"id\":4,\"method\":\"tools/call\",\"params\":{\"name\":\"arcl_screenshot\"}}");
	Check(-32602==ErrorCode(hiddenTool),"hidden tools must be rejected with -32602.");
	auto unknownTool=server.HandleLine(R"({"jsonrpc":"2.0","id":4,"method":"tools/call","params":{"name":"arcl_no_such_tool"}})");
	Check(-32602==ErrorCode(unknownTool),"unknown tools must be rejected with -32602.");

	// Arguments are read from params.arguments, whatever the member order.
	std::string calledName,typed;
	ArclJson::Value calledArguments;
	ArclMcpServer recorder([&](const std::string &name,const ArclJson::Value &arguments) -> ArclToolResult
	{
		calledName=name;
		calledArguments=arguments;
		if(const auto *text=arguments.Find("text"); nullptr!=text) typed=text->text;
		if(const auto *match=arguments.Find("text_match"); nullptr!=match) typed=match->text;
		if("arcl_type"==name) return std::string("{\"error\":{\"code\":\"bad_argument\",\"message\":\"x\"},\"machine\":\"towns\",\"state\":\"paused\",\"running\":false,\"frame\":3}");
		if("arcl_screenshot"==name)
		{
			ArclToolResult result("{\"machine\":\"towns\",\"state\":\"paused\",\"running\":false,\"frame\":3,\"width\":1}");
			result.images.push_back({"image/png","iVBORw0KGgo="});
			return result;
		}
		if("arcl_console_read"==name) return std::string("{\"lines\":[\"a\\u001b[0m\"]}");
		return std::string("{\"machine\":\"towns\",\"state\":\"paused\",\"running\":false,\"frame\":3}");
	});
	auto ordered=recorder.HandleLine(R"({"jsonrpc":"2.0","id":5,"method":"tools/call","params":{"arguments":{"name":"x","frames":2},"name":"arcl_run"}})");
	Check("arcl_run"==calledName,"the tool name must come from params.name, not from arguments.");
	int64_t frames=0;
	Check(nullptr!=calledArguments.Find("frames") && calledArguments.Find("frames")->GetInt64(frames) && 2==frames,"arguments must be passed through.");
	Check(Contains(ordered,"\"structuredContent\":{") && Contains(ordered,"\"isError\":false"),"success must carry structuredContent and isError false.");
	recorder.HandleLine(R"({"jsonrpc":"2.0","id":6,"method":"tools/call","params":{"name":"arcl_run","arguments":{"frames":1,"text_match":"max_frames \"q\""}}})");
	Check("arcl_run"==calledName && "max_frames \"q\""==typed,"string arguments must be decoded with their escapes, and a max_frames token inside a value is just text.");
	recorder.HandleLine(R"({"jsonrpc":"2.0","id":61,"method":"tools/call","params":{"name":"arcl_screenshot","arguments":{"grid":16}}})");
	Check(nullptr!=calledArguments.Find("grid"),"grid may be a number.");
	recorder.HandleLine(R"({"jsonrpc":"2.0","id":62,"method":"tools/call","params":{"name":"arcl_screenshot","arguments":{"grid":true}}})");
	Check(nullptr!=calledArguments.Find("grid") && calledArguments.Find("grid")->IsBool(),"grid may be a boolean.");
	Check(Contains(recorder.HandleLine(R"({"jsonrpc":"2.0","id":63,"method":"tools/call","params":{"name":"arcl_screenshot","arguments":{"grid":"8"}}})"),"-32602"),"grid must not be a string.");
	auto stringFrames=recorder.HandleLine(R"({"jsonrpc":"2.0","id":7,"method":"tools/call","params":{"name":"arcl_run","arguments":{"frames":"60"}}})");
	Check(-32602==ErrorCode(stringFrames),"a number given as a string must be rejected with -32602.");
	auto negativeFrames=recorder.HandleLine(R"({"jsonrpc":"2.0","id":8,"method":"tools/call","params":{"name":"arcl_run","arguments":{"frames":-1}}})");
	Check(Contains(negativeFrames,"\"isError\":true") && Contains(negativeFrames,"bad_argument") && Contains(negativeFrames,"\\\"frame\\\":0"),"an out-of-range number must be a bad_argument tool error with common fields.");
	Check(Contains(recorder.HandleLine(R"({"jsonrpc":"2.0","id":64,"method":"tools/call","params":{"name":"arcl_run","arguments":{"frames":36001}}})"),"limit_exceeded"),"more frames than a call may run must be limit_exceeded.");
	auto missing=recorder.HandleLine(R"({"jsonrpc":"2.0","id":9,"method":"tools/call","params":{"name":"arcl_key","arguments":{"key":"a"}}})");
	Check(Contains(missing,"\"isError\":true") && Contains(missing,"missing required argument action"),"a missing required argument must be a bad_argument tool error.");
	auto toolError=recorder.HandleLine(R"({"jsonrpc":"2.0","id":10,"method":"tools/call","params":{"name":"arcl_type","arguments":{"text":"\u3042"}}})");
	Check("\xE3\x81\x82"==typed,"\\u escapes must be decoded to UTF-8.");
	Check(Contains(toolError,"\"isError\":true"),"a payload with error must be sent with isError true.");
	auto image=recorder.HandleLine(R"({"jsonrpc":"2.0","id":11,"method":"tools/call","params":{"name":"arcl_screenshot","arguments":{}}})");
	Check(Contains(image,"{\"type\":\"image\",\"mimeType\":\"image/png\",\"data\":\"iVBORw0KGgo=\"}"),"images must be sent as MCP image blocks.");
	auto filled=recorder.HandleLine(R"({"jsonrpc":"2.0","id":12,"method":"tools/call","params":{"name":"arcl_console_read","arguments":{}}})");
	Check(Contains(filled,"\\\\u001b") && Contains(filled,"\\\"machine\\\":\\\"towns\\\""),"control characters must stay escaped and missing common fields must be filled.");

	// Protocol errors.
	auto garbage=server.HandleLine("{\"jsonrpc\":\"2.0\",\"id\":7,\"method\":");
	Check(-32700==ErrorCode(garbage) && Contains(garbage,"\"id\":null"),"unreadable JSON must get -32700 with id null.");
	auto notJson=server.HandleLine("not json");
	Check(-32700==ErrorCode(notJson),"non-JSON must get -32700.");
	auto batch=server.HandleLine(R"([{"jsonrpc":"2.0","id":9,"method":"tools/list"}])");
	Check(-32600==ErrorCode(batch),"batches are not supported.");
	auto noMethod=server.HandleLine(R"({"jsonrpc":"2.0","id":13})");
	Check(-32600==ErrorCode(noMethod) && Contains(noMethod,"\"id\":13"),"a request without method must get -32600 with its id.");
	auto unknownMethod=server.HandleLine(R"({"jsonrpc":"2.0","id":14,"method":"resources/list"})");
	Check(-32601==ErrorCode(unknownMethod),"unknown methods must get -32601.");
	auto ping=server.HandleLine(R"({"jsonrpc":"2.0","id":15,"method":"ping"})");
	Check(Contains(ping,"\"result\":{}"),"ping must return an empty result.");
	auto status=server.HandleLine("{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"tools/call\",\"params\":{\"name\":\"arcl_status\"}}");
	Check(Contains(status,"\\\"machine\\\":\\\"towns"),"arcl_status must identify the machine.");
	Check(!server.HandleLine("{\"jsonrpc\":\"2.0\",\"method\":\"notifications/initialized\"}").has_value(),"notifications must not receive responses.");
	Check(!server.HandleLine("{\"jsonrpc\":\"2.0\",\"method\":\"notifications/cancelled\",\"params\":{\"requestId\":3}}").has_value(),"no notification may receive a response.");
	Check(!server.HandleLine("{\"jsonrpc\":\"2.0\",\"method\":\"tools/call\",\"params\":{\"name\":\"arcl_status\"}}").has_value(),"a call without id is a notification and gets no response.");
	return 0;
}
