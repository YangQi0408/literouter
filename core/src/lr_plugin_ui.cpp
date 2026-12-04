module literouter.core;
import std;
import nlohmann.json;

#include "lr_js_plugins.h"

namespace literouter::detail {
namespace {
using json = nlohmann::json;

bool label(const json &text, std::size_t max) {
    if (text.is_string()) return !text.empty() && text.get_ref<const std::string &>().size() <= max;
    if (!text.is_object() || !text.contains("en") || text.size() > 2) return false;
    for (auto it = text.begin(); it != text.end(); ++it) {
        if ((it.key() != "en" && it.key() != "zh") || !it->is_string() || !label(*it, max)) return false;
    }
    return true;
}

bool allowedKeys(const json &node, std::initializer_list<std::string_view> keys) {
    if (!node.is_object()) return false;
    for (auto it = node.begin(); it != node.end(); ++it) {
        if (std::ranges::find(keys, it.key()) == keys.end()) return false;
    }
    return true;
}

const json kModelMapUi = {
    {"title", {{"en", "Model map"}, {"zh", "模型映射"}}},
    {"page", true}, {"panels", {"routes"}},
    {"fields", json::array({
        {{"key", "mapping"}, {"type", "string-map"}, {"label", {{"en", "Model mappings"}, {"zh", "模型映射"}}}},
        {{"key", "keep_upstream_name"}, {"type", "boolean"}, {"label", {{"en", "Keep upstream model name in responses"}, {"zh", "响应中保留上游模型名"}}}},
    })},
};
} // namespace

std::expected<json, std::string> pluginUi(const json &settings, std::string_view id) {
    const auto node = settings.find("ui");
    if (node == settings.end()) return id == "model-map" ? kModelMapUi : json{};
    const auto invalid = [] { return std::unexpected("Invalid plugin UI manifest"); };
    const auto &ui = *node;
    if (!allowedKeys(ui, {"title", "page", "panels", "fields", "actions"}) || !ui.contains("title") || !label(ui["title"], 128) ||
        (ui.contains("page") && !ui["page"].is_boolean())) return invalid();
    if (auto slots = ui.find("panels"); slots != ui.end()) {
        if (!slots->is_array() || slots->size() > 3) return invalid();
        std::set<std::string, std::less<>> seen;
        for (const auto &slot : *slots) {
            if (!slot.is_string()) return invalid();
            const auto &name = slot.get_ref<const std::string &>();
            if ((name != "providers" && name != "routes" && name != "settings") || !seen.insert(name).second) return invalid();
        }
    }
    if (const auto fields = ui.find("fields"); fields != ui.end()) {
        if (!fields->is_array() || fields->size() > 32) return invalid();
        std::set<std::string, std::less<>> seen;
        for (const auto &field : *fields) {
            if (!allowedKeys(field, {"key", "type", "label"}) || !field.contains("key") || !field["key"].is_string() ||
                !field.contains("type") || !field["type"].is_string() || !field.contains("label") || !label(field["label"], 160)) return invalid();
            const auto &key = field["key"].get_ref<const std::string &>();
            const auto &type = field["type"].get_ref<const std::string &>();
            if (!isPluginProtocolName(key) || key == "__proto__" || key == "constructor" || key == "prototype" ||
                !seen.insert(key).second || (type != "text" && type != "number" && type != "boolean" && type != "string-map")) return invalid();
        }
    }
    if (const auto actions = ui.find("actions"); actions != ui.end()) {
        if (!actions->is_array() || actions->empty() || actions->size() > 8) return invalid();
        std::set<std::string, std::less<>> seen;
        for (const auto &a : *actions) {
            if (!allowedKeys(a, {"key", "label", "path", "method", "results"}) || !a.contains("key") || !a["key"].is_string() ||
                !isPluginProtocolName(a["key"].get_ref<const std::string &>()) || !seen.insert(a["key"].get<std::string>()).second ||
                !a.contains("label") || !label(a["label"], 160) || !a.contains("path") || !a["path"].is_string() ||
                !fixedPluginPath(a["path"].get_ref<const std::string &>()) || !a.contains("method") ||
                (a["method"] != "GET" && a["method"] != "POST")) return invalid();
            if (const auto results = a.find("results"); results != a.end()) {
                if (!results->is_array() || results->size() > 16) return invalid();
                std::set<std::string, std::less<>> keys;
                for (const auto &r : *results) {
                    if (!allowedKeys(r, {"key", "label"}) || !r.contains("key") || !r["key"].is_string() ||
                        !isPluginProtocolName(r["key"].get_ref<const std::string &>()) || !keys.insert(r["key"].get<std::string>()).second ||
                        !r.contains("label") || !label(r["label"], 160)) return invalid();
                }
            }
        }
    }
    return ui;
}

bool validPluginOptions(const json &ui, const json &options) {
    const auto fields = ui.find("fields");
    if (fields == ui.end()) return true;
    for (const auto &field : *fields) {
        const auto value = options.find(field["key"].get_ref<const std::string &>());
        if (value == options.end()) continue;
        const auto &type = field["type"].get_ref<const std::string &>();
        if (type == "boolean" && !value->is_boolean()) return false;
        if (type == "number" && !value->is_number()) return false;
        if (type == "text" && (!value->is_string() || value->get_ref<const std::string &>().size() > 8192)) return false;
        if (type == "string-map") {
            if (!value->is_object() || value->size() > 256) return false;
            for (auto it = value->begin(); it != value->end(); ++it) {
                if (it.key().empty() || it.key().size() > 512 || !it->is_string() ||
                    it->get_ref<const std::string &>().size() > 8192) return false;
            }
        }
    }
    return true;
}
} // namespace literouter::detail
