module gale.core;
import std;
import nlohmann.json;

#include "lr_dump.h"
#include "lr_js_plugins.h"

namespace gale {
namespace {
namespace fs = std::filesystem;
using json = nlohmann::json;

constexpr std::size_t kMaxFile = 512 * 1024;
constexpr std::size_t kMaxPackage = 4 * 1024 * 1024;
constexpr std::size_t kMaxFiles = 128;
constexpr std::string_view kInvalidFiles = "Invalid plugin package files or size";
using Sources = std::map<std::string, std::string, std::less<>>;
struct Installed {
    std::string id;
    json settings;
};

bool scriptPath(std::string_view path) { return path.ends_with(".js") || path.ends_with(".mjs"); }

bool packageFile(std::string_view path) {
    return scriptPath(path) || path == "package.json" || path == detail::kPluginManifestFile ||
           path == detail::kLegacyPluginManifestFile;
}

bool portablePath(std::string_view path) {
    if (path.empty() || path.size() > 512 || !isValidUtf8(path)) return false;
    int depth = 0;
    for (const auto &part : path | std::views::split('/')) {
        const std::string_view name{part.begin(), part.end()};
        if (++depth > 9 || name.empty() || name.size() > 128 || name.ends_with('.') || name.ends_with(' ') ||
            name.find_first_of("\\:<>\"|?*") != std::string_view::npos ||
            std::ranges::any_of(name, [](unsigned char c) { return c < 0x20 || c == 0x7f; })) return false;
        const auto stem = toLower(name.substr(0, name.find('.')));
        if (stem == "con" || stem == "prn" || stem == "aux" || stem == "nul" ||
            (stem.size() == 4 && (stem.starts_with("com") || stem.starts_with("lpt")) &&
             stem.back() >= '0' && stem.back() <= '9')) return false;
    }
    return true;
}

std::expected<Installed, std::string> installPackage(const fs::path &directory, const Sources &files,
                                                     std::string id, std::string_view folder) {
    if (directory.empty()) return std::unexpected("Plugin installation requires a config path");
    std::size_t bytes = 0;
    std::set<std::string, std::less<>> paths;
    if (files.empty() || files.size() > kMaxFiles) return std::unexpected(std::string{kInvalidFiles});
    for (const auto &[path, source] : files) {
        if (!portablePath(path) || !packageFile(path) || source.size() > kMaxFile || !isValidUtf8(source) ||
            (bytes += source.size()) > kMaxPackage || !paths.insert(toLower(path)).second) {
            return std::unexpected(std::string{kInvalidFiles});
        }
    }

    json doc = json::object();
    std::string entry;
    // A package published before the rename still carries literouter.json; it
    // installs unchanged and is rewritten under the current name below.
    auto local = files.find(detail::kPluginManifestFile);
    if (local == files.end()) local = files.find(detail::kLegacyPluginManifestFile);
    if (local != files.end()) {
        doc = json::parse(local->second, nullptr, false);
        if (!doc.is_object()) return std::unexpected("Invalid plugin settings");
        if (auto value = doc.find("entry"); value != doc.end() && value->is_string()) entry = value->get<std::string>();
    } else if (const auto pkg = files.find("package.json"); pkg != files.end()) {
        const auto manifest = json::parse(pkg->second, nullptr, false);
        if (!manifest.is_object()) return std::unexpected("Invalid plugin settings");
        if (const auto magpie = manifest.find("magpie"); magpie != manifest.end() && magpie->is_object()) {
            for (const auto *key : {"middleware", "gateway"}) {
                if (auto value = magpie->find(key); value != magpie->end() && value->is_string()) {
                    entry = value->get<std::string>();
                    break;
                }
            }
        }
    } else if (files.size() == 1 && scriptPath(files.begin()->first)) {
        entry = files.begin()->first;
    }
    if (entry.empty()) return std::unexpected("Plugin package has no JavaScript entry");
    while (entry.starts_with("./")) entry.erase(0, 2);
    const auto script = files.find(entry);
    if (!scriptPath(entry) || !portablePath(entry) || script == files.end() || script->second.empty()) {
        return std::unexpected("Invalid plugin entry point");
    }
    if (id.empty()) {
        id = doc.contains("providers") && !folder.empty() ? std::string{folder} : pathToUtf8(pathFromUtf8(entry).stem());
        for (const std::string_view suffix : {".middleware", ".gateway"}) {
            if (id.ends_with(suffix)) id.resize(id.size() - suffix.size());
        }
    }
    if (!detail::isPluginProtocolName(id) || id.size() > 45 || !portablePath(id)) {
        return std::unexpected("Invalid plugin id; use lowercase letters, digits, underscores and hyphens");
    }
    const auto ui = detail::pluginUi(doc, id);
    if (!ui) return std::unexpected(ui.error());
    const auto oauth = detail::pluginOAuth(doc, id);
    if (!oauth) return std::unexpected(oauth.error());
    if (ui->contains("actions") && !oauth->has_value()) return std::unexpected("Plugin actions require OAuth");
    if (const auto options = doc.find("options"); options != doc.end() &&
        (!options->is_object() || !detail::validPluginOptions(*ui, *options))) {
        return std::unexpected("Plugin options do not match the declared fields");
    }
    doc["entry"] = entry;
    doc["enabled"] = false;
    const auto manifest = dumpJson(doc, 2) + '\n';
    if (manifest.size() > kMaxFile) return std::unexpected("Plugin settings are too large");

    std::error_code ec;
    fs::create_directories(directory, ec);
    if (ec) return std::unexpected("Cannot create plugin directory");
    // Publish only a complete package, with its disabled manifest in place.
    const auto staging = directory / (".install-" + hexId(8));
    if (!fs::create_directory(staging, ec)) return std::unexpected("Cannot reserve plugin installation directory");
    struct Cleanup {
        fs::path path;
        ~Cleanup() { std::error_code error; fs::remove_all(path, error); }
    } cleanup{staging};
    const auto target = directory / pathFromUtf8(id);
    if (fs::exists(fs::symlink_status(target, ec))) return std::unexpected("Plugin is already installed");
    if (ec && ec != std::errc::no_such_file_or_directory) return std::unexpected("Cannot read plugin directory");
    std::size_t count = 0;
    for (fs::directory_iterator it{directory, ec}, end; !ec && it != end; it.increment(ec)) {
        const auto name = pathToUtf8(it->path().filename());
        if (detail::isPluginProtocolName(name) && name.size() <= 45 &&
            fs::is_directory(it->symlink_status(ec)) &&
            fs::is_regular_file(detail::pluginManifestPath(it->path()), ec)) ++count;
        if (ec == std::errc::no_such_file_or_directory) ec.clear();
    }
    if (ec) return std::unexpected("Cannot read plugin directory");
    if (count >= 16) return std::unexpected("Plugin install limit reached");
    const auto write = [&](const fs::path &path, std::string_view contents) {
        fs::create_directories(path.parent_path(), ec);
        if (ec || fs::exists(path, ec) || ec) return false;
        std::ofstream file(path, std::ios::binary);
        file.write(contents.data(), static_cast<std::streamsize>(contents.size()));
        file.close();
        return static_cast<bool>(file);
    };
    for (const auto &[path, source] : files) {
        if (scriptPath(path) && !write(staging / pathFromUtf8(path), source)) return std::unexpected("Cannot copy plugin package");
    }
    if (!write(staging / detail::kPluginManifestFile, manifest)) return std::unexpected("Cannot save plugin settings");
    fs::rename(staging, target, ec);
    if (ec) {
        if (fs::exists(fs::symlink_status(target, ec))) return std::unexpected("Plugin is already installed");
        return std::unexpected("Cannot install plugin");
    }
    cleanup.path.clear();
    return Installed{std::move(id), std::move(doc)};
}
} // namespace

std::expected<std::string, std::string> installLocalPlugin(const fs::path &config_path,
                                                          const fs::path &source, std::string id) {
    std::error_code ec;
    const auto status = fs::symlink_status(source, ec);
    if (config_path.empty() || ec) return std::unexpected("Cannot read plugin package");
    Sources files;
    std::size_t bytes = 0;
    const auto read = [&](const fs::path &path, std::string name) {
        if (files.size() >= kMaxFiles) return false;
        const auto size = fs::file_size(path, ec);
        if (ec || size > kMaxFile || (bytes += size) > kMaxPackage) return false;
        std::ifstream in(path, std::ios::binary);
        std::string text(static_cast<std::size_t>(size), '\0');
        if (!in.read(text.data(), static_cast<std::streamsize>(text.size())) || in.peek() != std::char_traits<char>::eof()) return false;
        return files.emplace(std::move(name), std::move(text)).second;
    };
    if (fs::is_directory(status)) {
        for (fs::recursive_directory_iterator it{source, ec}, end; !ec && it != end; it.increment(ec)) {
            const auto &path = it->path();
            const auto entry = it->symlink_status(ec);
            if (ec) break;
            if (fs::is_directory(entry)) {
                if (path.filename() == "node_modules" || path.filename() == ".git" || it.depth() >= 8) it.disable_recursion_pending();
            } else if (fs::is_regular_file(entry)) {
                auto name = pathToUtf8(path.lexically_relative(source));
                std::ranges::replace(name, '\\', '/');
                if (packageFile(name) && !read(path, std::move(name))) return std::unexpected(std::string{kInvalidFiles});
            }
        }
        if (ec) return std::unexpected("Cannot read plugin package");
    } else if (!fs::is_regular_file(status) || !read(source, pathToUtf8(source.filename()))) {
        return std::unexpected(std::string{kInvalidFiles});
    }
    auto installed = installPackage(config_path.parent_path() / "plugins", files, std::move(id), pathToUtf8(source.filename()));
    if (!installed) return std::unexpected(installed.error());
    return std::move(installed->id);
}

std::expected<std::string, std::string> detail::JsPlugins::install(const json &upload) {
    const auto files = upload.find("files");
    const auto id = upload.find("id");
    const auto folder = upload.find("folder");
    if (files == upload.end() || !files->is_array() || files->size() > kMaxFiles ||
        (id != upload.end() && !id->is_string()) || (folder != upload.end() && !folder->is_string())) {
        return std::unexpected(std::string{kInvalidFiles});
    }
    Sources sources;
    for (const auto &file : *files) {
        const auto path = file.find("path");
        const auto source = file.find("source");
        if (path == file.end() || source == file.end() || !path->is_string() || !source->is_string() ||
            !sources.emplace(path->get<std::string>(), source->get<std::string>()).second) {
            return std::unexpected(std::string{kInvalidFiles});
        }
    }
    std::scoped_lock lock{reload_mutex_};
    auto installed = installPackage(directory_, sources, upload.value("id", ""), upload.value("folder", ""));
    if (!installed) return std::unexpected(installed.error());
    const auto &settings = installed->settings;
    const auto options = settings.find("options");
    auto plugin = std::make_shared<JsPlugin>(installed->id, options != settings.end() && options->is_object() ? *options : json::object());
    if (auto ui = pluginUi(settings, installed->id)) plugin->ui = std::move(*ui);
    plugin->declares_provider = (settings.contains("provider") && settings["provider"] == true) || settings.contains("providers");
    {
        std::scoped_lock publish{mutex_};
        std::erase_if(plugins_, [&](const auto &p) { return p->id == installed->id; });
        plugins_.push_back(std::move(plugin));
        std::ranges::sort(plugins_, {}, [](const auto &p) { return p->id; });
    }
    return std::move(installed->id);
}
} // namespace gale
