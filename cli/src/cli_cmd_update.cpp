#include <CLI/CLI.hpp>

#include <iostream>

#include "cli_context.hpp"
#include "cli_ui.hpp"

import literouter.core;
import nlohmann.json;

#include "cli_json.hpp"

namespace lrcli {
namespace {

using json = nlohmann::json;
using literouter::i18n::tr;

struct UpdateArgs {
    bool checkOnly = false;
    bool force = false;
    std::string version;
    std::string mirror;
};

void emitJson(const literouter::UpdateInfo &info,
              const std::optional<literouter::UpdateDownloadResult> &downloaded,
              const std::optional<literouter::UpdateApplyResult> &applied,
              const std::string &error = {}) {
    json out = json::object();
    out["current_version"] = info.current_version;
    out["latest_version"] = info.latest_version;
    out["tag"] = info.tag;
    out["platform"] = info.platform;
    out["release_url"] = info.release_url;
    out["update_available"] = info.update_available;
    out["asset_available"] = info.asset_available;
    if (info.asset_available) {
        out["asset"] = {
            {"name", info.asset.name},
            {"size", info.asset.size},
            {"download_url", info.asset.download_url},
        };
    }
    if (downloaded) {
        out["downloaded"] = {
            {"path", literouter::pathToUtf8(downloaded->file_path)},
            {"sha256", downloaded->sha256},
            {"bytes", downloaded->bytes},
        };
    }
    if (applied) {
        out["applied"] = applied->applied;
        out["staged_path"] = literouter::pathToUtf8(applied->staged_path);
        out["message"] = applied->message;
    }
    if (!error.empty()) {
        out["error"] = error;
    }
    std::println("{}", dumpJson(out, 2));
}

void runUpdate(Context &ctx, const UpdateArgs &args) {
    configureColor(ctx.noColor);

    literouter::UpdateCheckOptions opts;
    opts.kind = literouter::UpdateChannelKind::Cli;
    opts.target_version = args.version;
    opts.release_base = args.mirror;

    auto checked = literouter::checkForUpdate(opts);
    if (!checked) {
        if (ctx.json) {
            std::println("{}", dumpJson(json{{"error", checked.error()}}, 2));
        } else {
            printError(checked.error());
        }
        ctx.exitCode = kExitFail;
        return;
    }

    const literouter::UpdateInfo &info = *checked;
    const bool needs_install = args.force || !args.version.empty() || info.update_available;

    if (args.checkOnly || !needs_install) {
        if (ctx.json) {
            emitJson(info, std::nullopt, std::nullopt);
            return;
        }
        KeyValues kv;
        kv.add(tr("Current version"), "v" + info.current_version);
        kv.add(tr("Latest version"), info.tag);
        kv.add(tr("Platform"), info.platform);
        kv.add(tr("Status"), info.update_available ? paint(std::string{tr("Update available")}, "33;1")
                                                   : paint(std::string{tr("Up to date")}, "32"));
        if (info.asset_available) {
            kv.add(tr("Asset"),
                   info.asset.size > 0
                       ? std::format("{} ({})", info.asset.name,
                                     literouter::humanBytes(info.asset.size))
                       : info.asset.name);
        }
        if (!info.release_url.empty()) {
            kv.add(tr("Release URL"), info.release_url);
        }
        kv.print();
        return;
    }

    if (!info.asset_available) {
        const std::string msg = std::string{tr("No prebuilt release asset is available for this platform")};
        if (ctx.json) {
            emitJson(info, std::nullopt, std::nullopt, msg);
        } else {
            printError(msg);
        }
        ctx.exitCode = kExitFail;
        return;
    }

    if (!ctx.json && !ctx.quiet) {
        printNote(std::format("{} {} → {} ({})", tr("Downloading and verifying SHA-256..."),
                              "v" + info.current_version, info.tag, info.asset.name),
                  false);
    }

    const std::filesystem::path download_dir = literouter::defaultStateDir() / "updates";
    auto downloaded = literouter::downloadAndVerifyUpdate(info, download_dir);
    if (!downloaded) {
        if (ctx.json) {
            emitJson(info, std::nullopt, std::nullopt, downloaded.error());
        } else {
            printError(downloaded.error());
        }
        ctx.exitCode = kExitFail;
        return;
    }

    const std::filesystem::path self_exe = literouter::currentExecutablePath();
    auto applied = literouter::applyCliUpdate(downloaded->file_path, self_exe);
    if (!applied) {
        if (ctx.json) {
            emitJson(info, *downloaded, std::nullopt, applied.error());
        } else {
            printError(applied.error());
        }
        ctx.exitCode = kExitFail;
        return;
    }

    if (ctx.json) {
        emitJson(info, *downloaded, *applied, applied->applied ? std::string{} : applied->message);
    } else if (!applied->applied) {
        printError(applied->message);
    } else {
        printNote(std::format("{} ({})", tr("SHA-256 verified"), downloaded->sha256.substr(0, 16)),
                  ctx.quiet);
        printNote(std::format("{} · {} → {}", tr("Updated successfully"),
                              "v" + info.current_version, info.tag),
                  ctx.quiet);
        printNote(tr("Restart any running literouter service to use the new version"), ctx.quiet);
    }

    if (!applied->applied) {
        ctx.exitCode = kExitFail;
    }
}

} // namespace

void register_update(CLI::App &root, Context &ctx) {
    using literouter::i18n::tr;
    auto *cmd = root.add_subcommand("update",
                                    std::string{tr("Check for updates and upgrade literouter in place")});
    auto args = std::make_shared<UpdateArgs>();
    cmd->add_flag("--check", args->checkOnly,
                  std::string{tr("Only check for a newer release without downloading or installing")});
    cmd->add_option("--version", args->version,
                    std::string{tr("Install a specific release tag (e.g. v0.8.0)")});
    cmd->add_flag("--force", args->force,
                  std::string{tr("Reinstall even if already on the target version")});
    cmd->add_option("--mirror", args->mirror,
                    std::string{tr("Override the release download mirror base URL")});
    cmd->fallthrough();
    cmd->callback([&, args] { runUpdate(ctx, *args); });
}

} // namespace lrcli
