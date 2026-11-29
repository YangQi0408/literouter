#include <CLI/CLI.hpp>

#include "cli_context.hpp"
#include "cli_ui.hpp"

import literouter.core;
import nlohmann.json;

#include "cli_core.hpp"
#include "cli_json.hpp"

namespace lrcli {
namespace {
using json = nlohmann::json;
namespace fs = std::filesystem;

bool validId(std::string_view id) {
    return !id.empty() && id.size() <= 45 && std::ranges::all_of(id, [](char c) {
        return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_';
    });
}

std::string readSource(const fs::path &path) {
    std::error_code ec;
    if (!fs::is_regular_file(fs::symlink_status(path, ec))) return {};
    const auto size = fs::file_size(path, ec);
    if (ec || size > 512 * 1024) return {};
    std::ifstream input{path, std::ios::binary};
    std::string text(static_cast<std::size_t>(size), '\0');
    return input.read(text.data(), static_cast<std::streamsize>(text.size())) ? text : std::string{};
}

std::expected<void, std::string> install(const fs::path &directory, const fs::path &source,
                                         std::string id) {
    std::error_code ec;
    const bool package = fs::is_directory(fs::symlink_status(source, ec));
    fs::path entry = source.filename();
    json doc = json::object();
    if (package) {
        auto manifest = json::parse(readSource(source / "package.json"), nullptr, false);
        auto local = json::parse(readSource(source / "literouter.json"), nullptr, false);
        if (local.is_object()) {
            doc = std::move(local);
        } else if (manifest.is_object() && manifest.contains("magpie") && manifest["magpie"].is_object()) {
            const auto &magpie = manifest["magpie"];
            for (const auto *key : {"middleware", "gateway"}) {
                if (magpie.contains(key) && magpie[key].is_string()) { doc["entry"] = magpie[key]; break; }
            }
            // Magpie's options are examples, not defaults. Activate only the user's values.
        }
        if (!doc.contains("entry") || !doc["entry"].is_string()) return std::unexpected(tr("Plugin package has no JavaScript entry"));
        entry = literouter::pathFromUtf8(doc["entry"].get_ref<const std::string &>()).lexically_normal();
    }
    if (entry.empty() || entry.has_root_path() || *entry.begin() == ".." ||
        (entry.extension() != ".js" && entry.extension() != ".mjs") ||
        readSource(package ? source / entry : source).empty()) {
        return std::unexpected(tr("Invalid plugin entry point"));
    }
    if (id.empty()) {
        id = literouter::pathToUtf8(package && doc.contains("providers") && !source.filename().empty()
                                       ? source.filename() : entry.stem());
        for (const auto *suffix : {".middleware", ".gateway"}) {
            if (id.ends_with(suffix)) id.resize(id.size() - std::string_view{suffix}.size());
        }
    }
    if (!validId(id)) return std::unexpected(tr("Invalid plugin id; use lowercase letters, digits, underscores and hyphens"));
    const auto target = directory / literouter::pathFromUtf8(id);
    if (fs::exists(fs::symlink_status(target, ec))) return std::unexpected(tr("Plugin is already installed"));
    const auto staging = directory / (".install-" + literouter::hexId(8));
    if (!fs::create_directories(staging, ec)) return std::unexpected(tr("Cannot create plugin directory"));
    struct Cleanup {
        fs::path path;
        ~Cleanup() { std::error_code ec; fs::remove_all(path, ec); }
    } cleanup{staging};
    const auto copy = [&](const fs::path &file, const fs::path &relative) {
        fs::create_directories((staging / relative).parent_path(), ec);
        return !ec && fs::copy_file(file, staging / relative, ec);
    };
    if (package) {
        std::size_t files = 0;
        std::uintmax_t total_bytes = 0;
        for (fs::recursive_directory_iterator it{source, ec}, end; !ec && it != end; it.increment(ec)) {
            const auto &p = it->path();
            const auto status = it->symlink_status(ec);
            if (ec) break;
            if (fs::is_directory(status)) {
                if (p.filename() == "node_modules" || p.filename() == ".git" || it.depth() >= 8) it.disable_recursion_pending();
            } else if (fs::is_regular_file(status) && (p.extension() == ".js" || p.extension() == ".mjs")) {
                const auto size = fs::file_size(p, ec);
                if (ec || size > 512 * 1024 || ++files > 128 || (total_bytes += size) > 4 * 1024 * 1024 ||
                    !copy(p, p.lexically_relative(source))) return std::unexpected(tr("Plugin package exceeds limits or could not be copied"));
            }
        }
        if (ec || !fs::is_regular_file(staging / entry, ec)) return std::unexpected(tr("Cannot copy plugin package"));
    } else if (!copy(source, entry)) {
        return std::unexpected(tr("Cannot copy plugin package"));
    }
    doc["entry"] = literouter::pathToUtf8(entry);
    doc["enabled"] = false;
    std::ofstream out{staging / "literouter.json", std::ios::binary};
    out << dumpJson(doc, 2) << '\n';
    out.close();
    if (!out) return std::unexpected(tr("Cannot save plugin settings"));
    fs::rename(staging, target, ec);
    if (ec) return std::unexpected(tr("Cannot install plugin"));
    return {};
}

void running(Context &ctx, std::string_view path, std::optional<json> body = {}) {
    auto store = loadStore(ctx);
    if (!store) { ctx.exitCode = kExitConfig; return; }
    const auto address = adminBaseUrlOf(*store);
    if (address.empty()) { ctx.exitCode = kExitUnreachable; return; }
    const auto &key = store->config().server.api_key;
    const auto reply = body ? literouter::adminPost(address, path, dumpJson(*body), key)
                            : literouter::adminGet(address, path, key);
    auto data = json::parse(reply.body, nullptr, false);
    if (!reply.reachable) { printError(reply.error); ctx.exitCode = kExitUnreachable; return; }
    if (reply.status != 200) {
        printError(tr(data.is_object() && data.contains("error") && data["error"].is_object() ?
            data["error"].value("message", "Plugin operation failed") : "Plugin operation failed"));
        ctx.exitCode = kExitFail;
        return;
    }
    if (ctx.json || !data.is_object() || !data.contains("plugins") || !data["plugins"].is_array()) {
        std::println("{}", data.is_discarded() ? reply.body : dumpJson(data, 2));
        return;
    }
    if (data.contains("supported") && data["supported"] == false) printNote(tr("This build does not include JavaScript plugins"), ctx.quiet);
    Table table;
    table.column(tr("PLUGIN"));
    table.column(tr("STATE"));
    table.column(tr("DETAIL"));
    for (const auto &p : data["plugins"]) {
        table.row({p.value("id", ""), tr(p.value("enabled", false) ? "enabled" : "disabled"), tr(p.value("error", ""))});
    }
    table.print();
}
} // namespace

void register_plugins(CLI::App &root, Context &ctx) {
    auto *plugins = root.add_subcommand("plugin", tr("Manage JavaScript plugins"));
    plugins->require_subcommand(1);
    struct Args { std::string source, id, options; };
    auto args = std::make_shared<Args>();
    auto *add = plugins->add_subcommand("add", tr("Install a local JavaScript file or package (disabled)"));
    add->add_option("path", args->source, tr("Local JavaScript file or package directory"))->required();
    add->add_option("--id", args->id, tr("Plugin id"));
    add->callback([&, args] {
        auto result = install(configPathFor(ctx).parent_path() / "plugins", literouter::pathFromUtf8(args->source), args->id);
        if (!result) { printError(result.error()); ctx.exitCode = kExitFail; }
        else printNote(tr("Plugin installed disabled; reload plugins and enable it after reviewing its code"), ctx.quiet);
    });
    plugins->add_subcommand("list", tr("List installed plugins"))->callback([&] { running(ctx, "/plugins"); });
    plugins->add_subcommand("reload", tr("Reload local plugins"))->callback([&] { running(ctx, "/plugins/reload", json::object()); });
    for (bool enable : {true, false}) {
        auto *toggle = plugins->add_subcommand(enable ? "on" : "off", tr(enable ? "Enable a plugin" : "Disable a plugin"));
        toggle->add_option("id", args->id, tr("Plugin id"))->required();
        toggle->callback([&, args, enable] { running(ctx, "/plugins", json{{"id", args->id}, {"enabled", enable}}); });
    }
    auto *options = plugins->add_subcommand("options", tr("Set a plugin's JSON options"));
    options->add_option("id", args->id, tr("Plugin id"))->required();
    options->add_option("json", args->options, tr("JSON object"))->required();
    options->callback([&, args] {
        auto value = json::parse(args->options, nullptr, false);
        if (!value.is_object()) { printError(tr("Plugin options must be a JSON object")); ctx.exitCode = kExitConfig; return; }
        running(ctx, "/plugins", json{{"id", args->id}, {"options", std::move(value)}});
    });
}
} // namespace lrcli
