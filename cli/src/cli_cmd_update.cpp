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
    bool chinaMirror = false;
    bool chinaMirrorSet = false;
    std::string version;
    std::string channel;
    std::string source;
    std::string mirror;
    std::string releaseBase;
};

void emitJson(const literouter::UpdateInfo &info,
              const std::optional<literouter::UpdateDownloadResult> &downloaded,
              const std::optional<literouter::UpdateApplyResult> &applied,
              const std::string &error = {}) {
    json out = json::object();
    out["current_version"] = info.current_version;
    out["latest_version"] = info.latest_version;
    out["tag"] = info.tag;
    out["channel"] = info.channel;
    out["platform"] = info.platform;
    out["release_url"] = info.release_url;
    out["update_available"] = info.update_available;
    out["asset_available"] = info.asset_available;
    out["signature_verified"] = info.signature_verified;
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
            {"signature_verified", downloaded->signature_verified},
            {"attestation_verified", downloaded->attestation_verified},
            {"attestation_note", downloaded->attestation_note},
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

    literouter::ServerConfig cfg;
    if (auto store = literouter::ConfigStore::load(ctx.configPath)) {
        cfg = store->config().server;
    }

    const std::string effective_channel =
        !args.channel.empty() ? args.channel : (cfg.update_channel.empty() ? "every" : cfg.update_channel);
    const std::string effective_source =
        !args.source.empty() ? args.source : (cfg.update_source.empty() ? "auto" : cfg.update_source);
    const std::string effective_mirror =
        !args.mirror.empty() ? args.mirror : cfg.update_mirror;
    const bool effective_china =
        args.chinaMirrorSet ? args.chinaMirror : cfg.china_mirror;

    if (!effective_mirror.empty()) {
        if (auto check = literouter::validateUpdateMirror(effective_mirror); !check) {
            if (ctx.json) {
                std::println("{}", dumpJson(json{{"error", check.error()}}, 2));
            } else {
                printError(check.error());
            }
            ctx.exitCode = kExitFail;
            return;
        }
    }

    literouter::UpdateCheckOptions opts;
    opts.kind = literouter::UpdateChannelKind::Cli;
    opts.target_version = args.version;
    opts.channel = effective_channel;
    opts.source = effective_source;
    opts.mirror = effective_mirror;
    opts.china_mirror = effective_china;
    opts.release_base = args.releaseBase;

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
        kv.add(tr("Channel"), info.channel);
        kv.add(tr("Platform"), info.platform);
        kv.add(tr("Status"), info.update_available ? paint(std::string{tr("Update available")}, "33;1")
                                                   : paint(std::string{tr("Up to date")}, "32"));
        if (info.signature_verified) {
            kv.add(tr("Signature"), paint(std::string{tr("Ed25519 verified")}, "32"));
        }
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
    auto downloaded = literouter::downloadAndVerifyUpdate(
        info, download_dir, {}, 300, effective_mirror);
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
        if (downloaded->signature_verified) {
            printNote(tr("Ed25519 signature verified"), ctx.quiet);
        }
        if (downloaded->attestation_verified) {
            printNote(tr("SLSA build attestation verified"), ctx.quiet);
        } else if (!downloaded->attestation_note.empty()) {
            printNote(downloaded->attestation_note, ctx.quiet);
        }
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
    cmd->add_option("--channel", args->channel,
                    std::string{tr("Release channel: every, stable, or daily")});
    cmd->add_option("--source", args->source,
                    std::string{tr("Update metadata source: auto or github")});
    cmd->add_flag("--force", args->force,
                  std::string{tr("Reinstall even if already on the target version")});
    cmd->add_option("--mirror", args->mirror,
                    std::string{tr("GitHub download mirror prefix (e.g. https://gh-proxy.com/, or off)")});
    cmd->add_option("--release-base", args->releaseBase,
                    std::string{tr("Override the release download base URL directly")});
    auto *china_flag = cmd->add_flag("--china-mirror,!--no-china-mirror", args->chinaMirror,
                                     std::string{tr("Prefer jsDelivr China mirror for metadata")});
    cmd->fallthrough();
    cmd->callback([&, args, china_flag] {
        args->chinaMirrorSet = china_flag->count() > 0;
        runUpdate(ctx, *args);
    });
}

} // namespace lrcli
