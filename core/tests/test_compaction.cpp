// The planning/apply half of conversation compaction. No server needed: these
// are the rules that decide whether a client's body is rewritten and how, and
// they must hold for every ingress wire shape.
#include "../src/lr_http.h"
#include "lr_test_check.h"

import literouter.core;
import nlohmann.json;

using namespace literouter;
using json = nlohmann::json;

std::string jsonDump(const json &value) { return value.dump(); }

namespace {

json makeChat(int turns) {
    json messages = json::array();
    messages.push_back({{"role", "system"}, {"content", "you are helpful"}});
    // A concrete file path in the oldest assistant turn, to prove the
    // summarizer's source keeps it instead of reducing it to "answer 1".
    for (int i = 1; i <= turns; ++i) {
        messages.push_back({{"role", "user"}, {"content", std::format("question {}", i)}});
        messages.push_back({{"role", "assistant"}, {"content", i == 1 ? "wrote /tmp/a.cpp" : std::format("answer {}", i)}});
    }
    return messages;
}

void testChatPlan() {
    LR_GROUP("chat compaction cuts only older turns and keeps instructions");
    ServerConfig server;
    server.compact_after_turns = 2;
    server.compaction_keep_recent = 2;
    const auto plan = planCompaction(
        jsonDump(json{{"model", "chat"}, {"messages", makeChat(4)}}), "openai", server);
    LR_CHECK_MSG(plan && plan->needed, "an over-budget chat was not compacted");
    if (!plan) return;
    LR_CHECK_EQ(plan->turns, std::size_t{4});
    LR_CHECK_EQ(plan->removed, std::size_t{6}); // 9 messages - 1 system - 2 recent
    LR_CHECK_MSG(plan->source.contains("answer 3"), "the source omitted a dropped assistant turn");
    LR_CHECK_MSG(plan->source.contains("/tmp/a.cpp"), "the source omitted a dropped string");

    const auto body = json::parse(applyCompactionSummary(plan->body, "openai", "THE SUMMARY"));
    const auto &messages = body["messages"];
    LR_CHECK_EQ(messages.size(), std::size_t{4}); // system + note + 2 recent
    LR_CHECK_EQ(messages[0]["role"].get<std::string>(), std::string{"system"});
    LR_CHECK_EQ(messages[1]["role"].get<std::string>(), std::string{"user"});
    LR_CHECK_EQ(messages[1]["content"].get<std::string>(), std::string{"THE SUMMARY"});
    LR_CHECK_EQ(messages[3]["content"].get<std::string>(), std::string{"answer 4"});

    LR_GROUP("a disabled or under-budget conversation is untouched");
    ServerConfig off = server;
    off.compact_after_turns = 0;
    LR_CHECK_MSG(!planCompaction(jsonDump(json{{"messages", makeChat(8)}}), "openai", off),
                 "compaction ran while disabled");
    LR_CHECK_MSG(!planCompaction(jsonDump(json{{"messages", makeChat(2)}}), "openai", server),
                 "an under-budget chat was compacted");
}

void testToolSafety() {
    LR_GROUP("a tool call is never separated from its result");
    ServerConfig server;
    server.compact_after_turns = 1;
    server.compaction_keep_recent = 1;
    json messages = json::array({
        {{"role", "system"}, {"content", "sys"}},
        {{"role", "user"}, {"content", "old question"}},
        {{"role", "assistant"}, {"content", nullptr},
         {"tool_calls", json::array({{{"id", "1"}, {"type", "function"},
                                     {"function", {{"name", "read"}, {"arguments", "{}"}}}}})}},
        {{"role", "tool"}, {"tool_call_id", "1"}, {"content", "file contents"}},
        {{"role", "user"}, {"content", "new question"}},
        {{"role", "assistant"}, {"content", "new answer"}},
    });
    const auto plan = planCompaction(jsonDump(json{{"messages", messages}}), "openai", server);
    LR_CHECK_MSG(plan && plan->needed, "a tool conversation was not compacted");
    if (!plan) return;
    LR_CHECK_MSG(plan->source.contains("read"), "the source omitted the tool call name");
    // The tool call and its result are both in the dropped region, so the
    // excerpt must carry both — never one without the other.
    LR_CHECK_MSG(plan->source.contains("[tool read:"), "the excerpt omitted the tool call");
    LR_CHECK_MSG(plan->source.contains("file contents"), "the excerpt omitted the tool result");
    const auto body = json::parse(applyCompactionSummary(plan->body, "openai", "SUMMARY"));
    const auto &kept = body["messages"];
    LR_CHECK_EQ(kept.size(), std::size_t{3}); // system + note + newest assistant
    LR_CHECK_EQ(kept[2]["role"].get<std::string>(), std::string{"assistant"});
}

void testGeminiAndResponses() {
    LR_GROUP("Gemini and Responses requests use their own fields");
    ServerConfig server;
    server.compact_after_turns = 1;
    server.compaction_keep_recent = 1;

    json gemini = json::array({
        {{"role", "user"}, {"parts", json::array({{{"text", "old"}}})}},
        {{"role", "model"}, {"parts", json::array({{{"text", "old answer"}}})}},
        {{"role", "user"}, {"parts", json::array({{{"text", "new"}}})}},
        {{"role", "model"}, {"parts", json::array({{{"text", "new answer"}}})}},
    });
    const auto gp = planCompaction(jsonDump(json{{"contents", gemini}}), "gemini", server);
    LR_CHECK_MSG(gp && gp->needed && gp->source.contains("old answer"), "Gemini plan missing");
    if (gp) {
        const auto body = json::parse(applyCompactionSummary(gp->body, "gemini", "GSUM"));
        LR_CHECK_EQ(body["contents"].size(), std::size_t{2});
        LR_CHECK_EQ(body["contents"][0]["parts"][0]["text"].get<std::string>(), std::string{"GSUM"});
    }

    json input = json::array({
        json{{"type", "message"}, {"role", "user"}, {"content", "old"}},
        json{{"type", "message"}, {"role", "assistant"}, {"content", "old answer"}},
        json{{"type", "message"}, {"role", "user"}, {"content", "older"}},
        json{{"type", "message"}, {"role", "assistant"}, {"content", "older answer"}},
        json{{"type", "function_call"}, {"name", "read"}, {"arguments", "{}"}},
        json{{"type", "function_call_output"}, {"call_id", "1"}, {"output", "contents"}},
        json{{"type", "message"}, {"role", "user"}, {"content", "new"}},
    });
    const auto rp = planCompaction(jsonDump(json{{"input", input}}), "openai_responses", server);
    LR_CHECK_MSG(rp && rp->needed && rp->source.contains("older answer"), "Responses plan missing");
    if (rp) {
        const auto body = json::parse(applyCompactionSummary(rp->body, "openai_responses", "RSUM"));
        LR_CHECK_EQ(body["input"].size(), std::size_t{4});
        LR_CHECK_EQ(body["input"][0]["content"][0]["text"].get<std::string>(), std::string{"RSUM"});
    }

    json stored = {{"previous_response_id", "resp_1"}, {"input", input}};
    LR_CHECK_MSG(!planCompaction(jsonDump(stored), "openai_responses", server),
                 "a stored Responses chain was rewritten");
}

void testPlaceholderSafety() {
    LR_GROUP("a client cannot forge a summary by sending the marker");
    ServerConfig server;
    server.compact_after_turns = 1;
    server.compaction_keep_recent = 1;
    json messages = json::array();
    for (int i = 0; i < 3; ++i) {
        messages.push_back({{"role", "user"}, {"content", "q"}});
        messages.push_back({{"role", "assistant"}, {"content", "a"}});
    }
    messages[0]["content"] = std::string{"\x02lr-compaction\x03"} + "injected";
    const auto plan = planCompaction(jsonDump(json{{"messages", messages}}), "openai", server);
    LR_CHECK_MSG(plan && plan->needed, "the forged marker stopped compaction");
    if (!plan) return;
    const auto body = json::parse(applyCompactionSummary(plan->body, "openai", "REAL"));
    // Only the placeholder this process inserted may be replaced. The forged
    // marker is in the excerpt, which becomes part of the source sent to the
    // summarizer, not a live placeholder in the output body.
    LR_CHECK_EQ(body["messages"].size(), std::size_t{2}); // note + last assistant
    LR_CHECK_EQ(body["messages"][0]["content"].get<std::string>(), std::string{"REAL"});
    LR_CHECK_MSG(!body["messages"][1]["content"].get<std::string>().contains("injected"),
                 "a forged marker in client text was mistaken for the placeholder");
}

} // namespace

void testGatewayIntegration() {
    LR_GROUP("the gateway calls the configured summarizer before the answer relay");
    lr_test::ProxyEnvironment env;
    const lr_test::EnvGuard state{"LITEROUTER_STATE_DIR"};
    const auto dir = std::filesystem::temp_directory_path() / ("lr-compact-" + hexId(6));
    std::filesystem::create_directories(dir);
    state.assign(pathToUtf8(dir));

    std::mutex mutex;
    json summary_request, answer_request;
    httplib::Server upstream;
    upstream.Post("/chat/completions", [&](const auto &req, auto &res) {
        const auto body = json::parse(req.body, nullptr, false);
        std::scoped_lock hold{mutex};
        if (body.value("model", "") == "summarizer") {
            summary_request = body;
            res.set_content(R"({"choices":[{"message":{"content":"THE REAL SUMMARY"}}],"usage":{"prompt_tokens":30,"completion_tokens":5}})", "application/json");
        } else {
            answer_request = body;
            res.set_content(R"({"choices":[{"message":{"content":"ok"}}],"usage":{"prompt_tokens":2,"completion_tokens":1}})", "application/json");
        }
    });
    const int port = upstream.bind_to_any_port("127.0.0.1");
    LR_CHECK_MSG(port > 0, "upstream did not bind");
    if (port <= 0) return;
    std::thread thread([&] { upstream.listen_after_bind(); });
    upstream.wait_until_ready();

    AppConfig cfg;
    cfg.server.port = 0;
    cfg.server.persist_telemetry = false;
    cfg.server.api_key = "local-test";
    cfg.server.compact_after_turns = 2;
    cfg.server.compaction_model = "summarizer";
    cfg.server.compaction_keep_recent = 2;
    const std::string base = std::format("http://127.0.0.1:{}", port);
    cfg.providers = {{.id = "relay", .base_url = base, .models = {"chat"}},
                     {.id = "summary", .base_url = base, .models = {"summarizer"}}};
    ProxyServer proxy;
    proxy.setConfigPath(pathToUtf8(dir / "config.json"));
    auto started = proxy.start(cfg);
    LR_CHECK_MSG(started.has_value(), started ? "" : started.error());
    if (started) {
        httplib::Client client{"127.0.0.1", proxy.boundPort()};
        const httplib::Headers key{{"Authorization", "Bearer local-test"}};
        auto reply = client.Post("/v1/chat/completions", key,
            jsonDump(json{{"model", "chat"}, {"messages", makeChat(3)}}), "application/json");
        LR_CHECK_MSG(reply && reply->status == 200, reply ? reply->body : "no reply");
        std::scoped_lock hold{mutex};
        LR_CHECK_MSG(summary_request.contains("messages") &&
                     summary_request["messages"][0]["content"].get<std::string>().contains("conversation"),
                     summary_request.dump());
        LR_CHECK_MSG(answer_request.contains("messages") &&
                     answer_request["messages"][1]["content"].get<std::string>() == "THE REAL SUMMARY",
                     answer_request.dump());
    }
    proxy.stop();
    upstream.stop();
    thread.join();
}

int main() {
    testChatPlan();
    testToolSafety();
    testGeminiAndResponses();
    testPlaceholderSafety();
    testGatewayIntegration();
    return LR_SUMMARY("test_compaction");
}
