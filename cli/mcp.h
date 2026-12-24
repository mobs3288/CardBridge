#pragma once

namespace cardbridge {

// `cardbridge mcp`: a Model Context Protocol server over stdio (one JSON-RPC 2.0 message per
// line), so an agent can drive CardBridge itself: convert a card, inspect it, check a library
// and capture the viewer's window as a PNG. Runs until stdin closes.
int RunMcpServer();

} // namespace cardbridge
