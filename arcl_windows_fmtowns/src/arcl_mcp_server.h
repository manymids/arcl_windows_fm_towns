#ifndef ARCL_MCP_SERVER_IS_INCLUDED
#define ARCL_MCP_SERVER_IS_INCLUDED

#include <cstdint>
#include <optional>
#include <functional>
#include <string>
#include <utility>
#include <vector>

#include "arcl_json.h"

#define ARCL_SERVER_NAME "tsugaru-arcl"
#define ARCL_SERVER_VERSION "0.2.0"
#define ARCL_SPEC_VERSION "0.6"

/*! An image block attached to a tools/call result. */
struct ArclToolImage
{
	std::string mimeType;
	std::string base64;
};

/*! What a tool handler returns: the payload (one JSON object) and optional
    image blocks.  A payload with a top-level "error" member is a tool
    failure and is sent with isError:true (ARCL 0.6, 12.1). */
struct ArclToolResult
{
	std::string payload;
	std::vector <ArclToolImage> images;

	ArclToolResult()=default;
	ArclToolResult(std::string payload) : payload(std::move(payload)) {}
	ArclToolResult(const char payload[]) : payload(payload) {}
};

/*! stdio MCP JSON-RPC layer (ARCL common spec 0.6, chapter 12).

    It owns neither stdin/stdout nor the emulator.  Each input line is parsed
    as JSON; tool arguments are checked against the tool's inputSchema before
    the handler is called, so handlers see arguments of the declared types.
    Keeping framing separate makes the transport testable without a ROM.
*/
class ArclMcpServer
{
public:
	using ToolHandler=std::function <ArclToolResult (const std::string &name,const ArclJson::Value &arguments)>;
	using ToolVisibility=std::function <bool (const std::string &name)>;
	/*! Returns the common reply fields as JSON object members without braces,
	    e.g. "machine":"towns","state":"paused","running":false,"frame":0 */
	using CommonFields=std::function <std::string (void)>;

	enum Validation
	{
		ARGS_OK,
		ARGS_WRONG_TYPE,   // JSON-RPC -32602
		ARGS_BAD_VALUE,    // tool error bad_argument (range, enum, missing)
		ARGS_OVER_LIMIT,   // tool error limit_exceeded (more frames than a call may run)
	};

	explicit ArclMcpServer(ToolHandler toolHandler={},ToolVisibility toolVisibility={},CommonFields commonFields={});
	std::optional <std::string> HandleLine(const std::string &line) const;

	static bool IsKnownTool(const std::string &name);
	/*! Checks arguments against the tool's inputSchema (types, enums,
	    minimum/maximum, required).  Members not in the schema are ignored. */
	static Validation ValidateArguments(const std::string &name,const ArclJson::Value &arguments,std::string &message);
	/*! Newest first. */
	static const std::vector <std::string> &SupportedProtocolVersions(void);

private:
	static std::string Error(const std::string &id,int code,const std::string &message);
	static std::string Result(const std::string &id,const std::string &result);
	std::string Common(void) const;
	std::string ToolCall(const ArclJson::Value &params,const std::string &id) const;
	std::string ToolResultJson(const ArclToolResult &result) const;
	std::string ToolErrorPayload(const char code[],const std::string &message) const;
	ToolHandler toolHandler;
	ToolVisibility toolVisibility;
	CommonFields commonFields;
};

#endif
