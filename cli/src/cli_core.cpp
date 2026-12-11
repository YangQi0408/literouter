#include "cli_context.hpp"
#include "cli_ui.hpp"

import gale.core;

#include "cli_core.hpp"

namespace lrcli {

std::filesystem::path configPathFor(const Context &ctx) {
    if (!ctx.configPath.empty()) {
        return gale::pathFromUtf8(ctx.configPath);
    }
    return gale::defaultConfigPath();
}

std::optional<gale::ConfigStore> loadStoreAt(const std::filesystem::path &path) {
    auto loaded = gale::ConfigStore::load(path);
    if (!loaded) {
        printError(std::format("cannot use config `{}`: {}", gale::pathToUtf8(path),
                               loaded.error()));
        printHint(std::format("fix the file, or rewrite it with `gale config init --force "
                              "--config {}`",
                              gale::pathToUtf8(path)));
        return std::nullopt;
    }
    return std::move(*loaded);
}

std::optional<gale::ConfigStore> loadStore(const Context &ctx) {
    return loadStoreAt(configPathFor(ctx));
}

std::string baseUrlOf(const gale::AppConfig &config) {
    return gale::serverBaseUrl(config.server);
}

std::string adminBaseUrlOf(const gale::ConfigStore &store) {
    const auto url = gale::runningServerBaseUrl(store.config().server, store.path());
    // The client reports an invalid address cleanly if no dynamic instance is
    // found; never guess a different config's port or send its credential there.
    return url ? *url : baseUrlOf(store.config());
}

std::string clientBaseUrlOf(const gale::AppConfig &config) {
    return gale::serverBaseUrl(config.server, "/v1");
}

void printIssues(const gale::ValidationReport &report, std::ostream &out) {
    if (report.issues.empty()) {
        out << paint("no validation issues", "32") << "\n";
        return;
    }
    Table table;
    table.column("LEVEL");
    table.column("PATH");
    table.column("MESSAGE");
    for (const auto &issue : report.issues) {
        const std::string level = issue.levelName();
        table.row({colorLevel(level, level), issue.path, std::string(gale::i18n::tr(issue.message))});
    }
    table.print(out);
    out << report.summary() << "\n";
}

std::vector<gale::Candidate> routingOrder(const gale::AppConfig &config,
                                                const std::string &model) {
    gale::Router router;
    router.setConfig(config);
    return router.candidatesFor(model);
}

std::string describeApiKey(const std::string &raw) {
    if (gale::isSecretReference(raw)) {
        const std::string name = gale::secretReferenceName(raw);
        return name.empty() ? std::string{"$<malformed>"} : "$" + name;
    }
    if (raw.empty()) {
        return "(none)";
    }
    return gale::maskSecret(raw);
}

} // namespace lrcli
