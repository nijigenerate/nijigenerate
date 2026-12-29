void testMcpToolNames() {
    namespace mcp = nijigenerate::providers::mcp;
    namespace commands = nijigenerate::commands;
    using Text = nijigenerate::compat::RetainedString;
    using Json = mcp::Json;
    // The server and the scope build their catalogs separately. Collisions
    // after sanitizing a key must produce the same unique names in both.
    commands::detail::McpToolNames first, second;
    const auto className = [] { return Text::fromStaticLiteral("demo.ExampleCommand"); };
    const std::string prefix(55, 'a');
    std::unordered_set<std::string> generated;
    for (const auto& id : {prefix, prefix + "X", prefix + "Y", prefix + ".Z", prefix + "_Z", prefix, prefix}) {
        const auto tool = first.add(id, className);
        require(tool.name == second.add(id, className).name && tool.name.size() <= 55 &&
            !tool.name.empty() && generated.insert(tool.name).second,
            Text::fromStaticLiteral("Long and colliding MCP keys must resolve consistently"));
    }
    require(generated.contains(prefix), Text::fromStaticLiteral("Keep the full 55-character name"));
    struct Transport final : mcp::stdio::Transport {
        MessageHandler handler;
        Json response;
        void setMessageHandler(MessageHandler value) override { handler = value; }
        void handleMessage(Json value) override { handler(value); }
        void sendMessage(Json value) override { response = value; }
        void run() override {}
        void close() override {}
        Json request(std::string_view method, mcp::Object params = {}) {
            mcp::Object message;
            message["jsonrpc"] = "2.0";
            message["id"] = 1;
            message["method"] = mcp::jsonString(mcp::text(method));
            message["params"] = params;
            handleMessage(message);
            return response.sourceIndexValue("result");
        }
    };
    auto transport = std::make_shared<Transport>();
    mcp::server::MCPServer server(transport);
    nijigenerate::api::mcp::server::detail::registerTools(server);
    transport->request("initialize");
    auto catalog = transport->request("tools/list").sourceIndexValue("tools");
    std::unordered_set<std::string> names;
    for (auto tool : catalog.sourceArrayValue()) {
        const auto name = tool.sourceIndexValue("name").as_string();
        require(!name.empty() && name.size() <= 55 && names.emplace(name.view()).second,
            Text::fromStaticLiteral("MCP tool names must be unique and fit the mcp__ng__ prefix"));
        require(tool.sourceIndexValue("inputSchema").is_object(),
            Text::fromStaticLiteral("Every MCP tool must have an input schema"));
    }
    require(names.contains("PsdDepthDialogCommand_SetPsdDepthDialogLayerMappingAuto"),
        Text::fromStaticLiteral("A tool name exactly 55 characters long must stay unchanged"));
    auto registration = commands::ngPushCommandScope(
        commands::ngCommandScope<commands::depth::psd_dialog::PsdDepthDialogCommandScope>());
    auto scope = std::make_shared<commands::GetCurrentCommandScopeCommand>()->runTyped(nullptr)->result;
    registration->close();
    auto available = scope.sourceIndexValue("availableCommands");
    unsigned renamed = 0;
    for (auto item : available.sourceArrayValue()) {
        auto id = std::string(item.sourceIndexValue("commandId").as_string().view());
        const auto name = std::string(item.sourceIndexValue("tool").as_string().view());
        require(names.contains(name), Text::fromStaticLiteral("Scope tool must be in tools/list"));
        if (!name.starts_with("PsdDepthDialog_")) continue;
        ++renamed;
        require(id.starts_with("PsdDepthDialogCommand.") && id.size() > 55,
            Text::fromStaticLiteral("Only overlong PSD tool names should change, preserving command IDs"));
        id[id.find('.')] = '_';
        require(!names.contains(id), Text::fromStaticLiteral("Legacy names must be hidden from tools/list"));
        // Invalid arguments exercise lookup and validation without running a mutating command.
        const auto validate = [&](const std::string& spelling) {
            mcp::Object params;
            params["name"] = mcp::jsonString(mcp::text(spelling));
            params["arguments"] = mcp::Object{};
            auto result = transport->request("tools/call", params);
            require(result.sourceIndexValue("isError").as_bool(),
                Text::fromStaticLiteral("PSD commands require a layer path"));
            return result.sourceIndexValue("content").sourceArrayValue()[0].sourceIndexValue("text").as_string();
        };
        require(validate(id) == validate(name),
            Text::fromStaticLiteral("Old and published names must reach the same input validation"));
    }
    require(renamed == 5, Text::fromStaticLiteral("Expected five shortened PSD depth dialog tools"));
}
