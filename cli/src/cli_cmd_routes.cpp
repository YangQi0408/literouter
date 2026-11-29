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

struct AddOptions {
    std::string model;
    std::vector<std::string> targets;
    std::string policy;
    bool noEnable = false;
};

struct ToggleOptions {
    std::string model;
};

bool isKnownPolicy(std::string_view policy) {
    const auto slash = policy.find('/');
    if (slash != std::string_view::npos && slash > 0 && slash + 1 < policy.size() && policy.size() <= 94 &&
        policy.find('/', slash + 1) == std::string_view::npos &&
        std::ranges::all_of(policy, [](char c) { return (c >= 'a' && c <= 'z') ||
            (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '/'; })) return true;
    return policy == "priority" || policy == "fastest" || policy == "cheapest" ||
           policy == "round_robin";
}

bool hasGroupMember(const literouter::AppConfig &config, std::string_view group,
                    bool *anyEnabled = nullptr) {
    bool found = false;
    bool enabled = false;
    for (const auto &provider : config.providers) {
        if (std::ranges::find(provider.groups, group) != provider.groups.end()) {
            found = true;
            if (provider.enabled) {
                enabled = true;
            }
        }
    }
    if (anyEnabled != nullptr) {
        *anyEnabled = enabled;
    }
    return found;
}

std::expected<literouter::RouteTarget, std::string> parseTargetSpec(std::string_view spec) {
    literouter::RouteTarget target;
    std::string_view body = spec;
    if (const auto pipe = spec.rfind('|'); pipe != std::string_view::npos) {
        target.policy = literouter::trim(spec.substr(pipe + 1));
        if (!target.policy.empty() && !isKnownPolicy(target.policy)) {
            return std::unexpected(std::format(
                "unknown target policy `{}` (expected priority, fastest, cheapest, round_robin, or plugin/strategy)",
                target.policy));
        }
        body = spec.substr(0, pipe);
    }
    if (body.starts_with("@")) {
        const std::string_view rest = body.substr(1);
        const auto sep = rest.find(':');
        target.group = std::string{sep == std::string_view::npos ? rest : rest.substr(0, sep)};
        target.model =
            sep == std::string_view::npos ? std::string{} : std::string{rest.substr(sep + 1)};
        if (target.group.empty()) {
            return std::unexpected("group target `@...` has an empty group name");
        }
        return target;
    }
    if (body.starts_with("route:")) {
        const std::string_view rest = body.substr(6);
        const auto sep = rest.find(':');
        target.route = std::string{sep == std::string_view::npos ? rest : rest.substr(0, sep)};
        target.model =
            sep == std::string_view::npos ? std::string{} : std::string{rest.substr(sep + 1)};
        if (target.route.empty()) {
            return std::unexpected("route target `route:...` has an empty route name");
        }
        return target;
    }
    const auto sep = body.find(':');
    target.provider = std::string{sep == std::string_view::npos ? body : body.substr(0, sep)};
    target.model =
        sep == std::string_view::npos ? std::string{} : std::string{body.substr(sep + 1)};
    if (target.provider.empty()) {
        return std::unexpected("target has no relay id");
    }
    return target;
}

std::string renderTargets(const literouter::RouteConfig &route,
                          const literouter::AppConfig &config) {
    std::string out;
    for (std::size_t i = 0; i < route.targets.size(); ++i) {
        if (i > 0) {
            out += " → ";
        }
        const auto &target = route.targets[i];
        std::string hop;
        bool disabled = false;
        if (!target.group.empty()) {
            hop = "@" + target.group;
            bool anyEnabled = false;
            const bool exists = hasGroupMember(config, target.group, &anyEnabled);
            disabled = !exists || !anyEnabled;
        } else if (!target.route.empty()) {
            hop = "route:" + target.route;
            const literouter::RouteConfig *ref = config.route(target.route);
            if (ref == nullptr) {
                ref = config.matchRoute(target.route);
            }
            disabled = ref == nullptr || !ref->enabled;
        } else {
            hop = target.provider;
            const literouter::ProviderConfig *provider = config.provider(target.provider);
            disabled = provider == nullptr || !provider->enabled;
        }
        if (!target.model.empty()) {
            hop += ":" + target.model;
        }
        if (!target.policy.empty()) {
            hop += " [" + target.policy + "]";
        }
        if (disabled) {
            out += dim(hop) + dim(" (disabled)");
        } else {
            out += hop;
        }
    }
    return out.empty() ? dim("(no targets)") : out;
}

bool saveOrFail(Context &ctx, const literouter::ConfigStore &store) {
    if (auto saved = store.save(); !saved) {
        printError(
            std::format("cannot write config `{}`: {}", literouter::pathToUtf8(store.path()),
                        saved.error()));
        ctx.exitCode = kExitFail;
        return false;
    }
    return true;
}

void runList(Context &ctx) {
    configureColor(ctx.noColor);
    auto storeOpt = loadStore(ctx);
    if (!storeOpt) {
        ctx.exitCode = kExitConfig;
        return;
    }
    const literouter::AppConfig &config = storeOpt->config();

    if (ctx.json) {
        json array = json::array();
        for (const auto &route : config.routes) {
            json targets = json::array();
            for (const auto &target : route.targets) {
                json node = json::object();
                if (!target.provider.empty()) {
                    const literouter::ProviderConfig *provider = config.provider(target.provider);
                    node["provider"] = target.provider;
                    node["disabled"] = provider == nullptr || !provider->enabled;
                } else if (!target.group.empty()) {
                    bool anyEnabled = false;
                    const bool exists = hasGroupMember(config, target.group, &anyEnabled);
                    node["group"] = target.group;
                    node["disabled"] = !exists || !anyEnabled;
                } else if (!target.route.empty()) {
                    const literouter::RouteConfig *ref = config.route(target.route);
                    if (ref == nullptr) ref = config.matchRoute(target.route);
                    node["route"] = target.route;
                    node["disabled"] = ref == nullptr || !ref->enabled;
                }
                node["model"] = target.model;
                if (!target.policy.empty()) {
                    node["policy"] = target.policy;
                }
                targets.push_back(std::move(node));
            }
            json node = json::object();
            node["model"] = route.model;
            node["enabled"] = route.enabled;
            if (!route.policy.empty()) {
                node["policy"] = route.policy;
            }
            node["targets"] = std::move(targets);
            array.push_back(std::move(node));
        }
        json root = json::object();
        root["path"] = literouter::pathToUtf8(storeOpt->path());
        root["routes"] = std::move(array);
        std::println("{}", dumpJson(root, 2));
        return;
    }

    if (config.routes.empty()) {
        printInfo(std::format("no routes configured in {}",
                              literouter::pathToUtf8(storeOpt->path())));
        printHint("add one with `literouter routes add <model> --target <relay>`");
        return;
    }

    Table table;
    table.column("MODEL");
    table.column("STATE");
    table.column("POLICY");
    table.column("FAILOVER CHAIN");
    for (const auto &route : config.routes) {
        table.row({route.model,
                   colorEnabled(route.enabled, route.enabled ? "enabled" : "disabled"),
                   route.policy.empty() ? dim("(default)") : route.policy,
                   renderTargets(route, config)});
    }
    table.print();
}

void runAdd(Context &ctx, const AddOptions &opts) {
    configureColor(ctx.noColor);
    auto storeOpt = loadStore(ctx);
    if (!storeOpt) {
        ctx.exitCode = kExitConfig;
        return;
    }
    literouter::AppConfig &config = storeOpt->config();

    if (!opts.policy.empty() && !isKnownPolicy(opts.policy)) {
        printError(std::format(
            "unknown routing policy `{}` (expected priority, fastest, cheapest, round_robin, or plugin/strategy)",
            opts.policy));
        ctx.exitCode = kExitConfig;
        return;
    }

    // `add` is additive: a model that already has a route gets the new hops
    // appended to its failover chain, a model without one gets a fresh route.
    literouter::RouteConfig *route = nullptr;
    for (auto &candidate : config.routes) {
        if (candidate.model == opts.model) {
            route = &candidate;
            break;
        }
    }
    const bool created = route == nullptr;
    if (created && opts.targets.empty()) {
        printError(std::format("at least one --target is required when adding route `{}`",
                               opts.model));
        ctx.exitCode = kExitConfig;
        return;
    }
    literouter::RouteConfig fresh;
    if (created) {
        fresh.model = opts.model;
        fresh.enabled = !opts.noEnable;
        route = &fresh;
    }
    if (!opts.policy.empty()) {
        route->policy = opts.policy;
    }

    std::size_t added = 0;
    std::size_t skipped = 0;
    for (const auto &spec : opts.targets) {
        auto parsed = parseTargetSpec(spec);
        if (!parsed) {
            printError(std::format("--target `{}` for route `{}`: {}", spec, opts.model,
                                   parsed.error()));
            ctx.exitCode = kExitConfig;
            return;
        }
        literouter::RouteTarget target = std::move(*parsed);
        if (!target.provider.empty()) {
            if (config.provider(target.provider) == nullptr) {
                printError(std::format("--target `{}` names relay `{}`, which is not in {}", spec,
                                       target.provider, literouter::pathToUtf8(storeOpt->path())));
                printHint(std::format("add it first with `literouter providers add {} --base-url …`",
                                      target.provider));
                ctx.exitCode = kExitConfig;
                return;
            }
        } else if (!target.group.empty()) {
            if (!hasGroupMember(config, target.group)) {
                printError(std::format("--target `{}` names group `{}`, which has no relays in {}",
                                       spec, target.group, literouter::pathToUtf8(storeOpt->path())));
                printHint(std::format("tag a relay first with `literouter providers groups <id> --add {}`",
                                      target.group));
                ctx.exitCode = kExitConfig;
                return;
            }
        } else if (!target.route.empty()) {
            if (config.route(target.route) == nullptr &&
                config.matchRoute(target.route) == nullptr) {
                printError(std::format("--target `{}` forwards to route `{}`, which is not in {}",
                                       spec, target.route, literouter::pathToUtf8(storeOpt->path())));
                ctx.exitCode = kExitConfig;
                return;
            }
        }
        const bool duplicate = std::ranges::any_of(
            route->targets, [&](const literouter::RouteTarget &existing) {
                return existing.provider == target.provider && existing.group == target.group &&
                       existing.route == target.route && existing.model == target.model &&
                       existing.policy == target.policy;
            });
        if (duplicate) {
            ++skipped;
            continue;
        }
        route->targets.push_back(std::move(target));
        ++added;
    }

    if (created) {
        config.routes.push_back(std::move(fresh));
    }
    if (!saveOrFail(ctx, *storeOpt)) {
        return;
    }

    const literouter::RouteConfig &saved = *config.route(opts.model);
    if (ctx.json) {
        json targets = json::array();
        for (const auto &target : saved.targets) {
            json node = json::object();
            if (!target.provider.empty()) node["provider"] = target.provider;
            if (!target.group.empty()) node["group"] = target.group;
            if (!target.route.empty()) node["route"] = target.route;
            node["model"] = target.model;
            if (!target.policy.empty()) node["policy"] = target.policy;
            targets.push_back(std::move(node));
        }
        json root = json::object();
        root["changed"] = created ? "route-added" : "route-extended";
        root["path"] = literouter::pathToUtf8(storeOpt->path());
        root["model"] = saved.model;
        root["enabled"] = saved.enabled;
        if (!saved.policy.empty()) root["policy"] = saved.policy;
        root["hops_added"] = added;
        root["hops_skipped"] = skipped;
        root["targets"] = std::move(targets);
        std::println("{}", dumpJson(root, 2));
        return;
    }

    KeyValues info;
    info.add(created ? "added route" : "extended route", saved.model);
    info.add("hops added", std::format("{}", added));
    if (skipped > 0) {
        info.add("hops already present", std::format("{}", skipped));
    }
    info.add("state", colorEnabled(saved.enabled, saved.enabled ? "enabled" : "disabled"));
    if (!saved.policy.empty()) {
        info.add("policy", saved.policy);
    }
    info.add("chain", renderTargets(saved, config));
    info.add("saved to", literouter::pathToUtf8(storeOpt->path()));
    info.print();
}

void runRemove(Context &ctx, const ToggleOptions &opts) {
    configureColor(ctx.noColor);
    auto storeOpt = loadStore(ctx);
    if (!storeOpt) {
        ctx.exitCode = kExitConfig;
        return;
    }
    literouter::AppConfig &config = storeOpt->config();
    if (config.route(opts.model) == nullptr) {
        printError(
            std::format("no route `{}` in {}", opts.model,
                        literouter::pathToUtf8(storeOpt->path())));
        ctx.exitCode = kExitConfig;
        return;
    }
    std::erase_if(config.routes,
                  [&](const literouter::RouteConfig &r) { return r.model == opts.model; });
    if (!saveOrFail(ctx, *storeOpt)) {
        return;
    }

    if (ctx.json) {
        json root = json::object();
        root["changed"] = "route-removed";
        root["path"] = literouter::pathToUtf8(storeOpt->path());
        root["model"] = opts.model;
        std::println("{}", dumpJson(root, 2));
        return;
    }
    printInfo(std::format("removed route `{}` from {} ({} route(s) remain)", opts.model,
                          literouter::pathToUtf8(storeOpt->path()), config.routes.size()));
}

void runToggle(Context &ctx, const ToggleOptions &opts, bool enable) {
    configureColor(ctx.noColor);
    auto storeOpt = loadStore(ctx);
    if (!storeOpt) {
        ctx.exitCode = kExitConfig;
        return;
    }
    literouter::AppConfig &config = storeOpt->config();
    literouter::RouteConfig *route = nullptr;
    for (auto &candidate : config.routes) {
        if (candidate.model == opts.model) {
            route = &candidate;
            break;
        }
    }
    if (route == nullptr) {
        printError(std::format("no route `{}` in {}", opts.model,
                               literouter::pathToUtf8(storeOpt->path())));
        ctx.exitCode = kExitConfig;
        return;
    }
    route->enabled = enable;
    if (!saveOrFail(ctx, *storeOpt)) {
        return;
    }

    if (ctx.json) {
        json root = json::object();
        root["changed"] = enable ? "route-enabled" : "route-disabled";
        root["path"] = literouter::pathToUtf8(storeOpt->path());
        root["model"] = opts.model;
        std::println("{}", dumpJson(root, 2));
        return;
    }
    printInfo(std::format("route `{}` is now {} in {}", opts.model,
                          colorEnabled(enable, enable ? "enabled" : "disabled"),
                          literouter::pathToUtf8(storeOpt->path())));
}

void registerList(CLI::App &parent, Context &ctx) {
    CLI::App *sub = parent.add_subcommand("list", lrcli::tr("List the route table"));
    sub->fallthrough();
    sub->callback([&ctx] { runList(ctx); });
}

void registerAdd(CLI::App &parent, Context &ctx) {
    auto opts = std::make_shared<AddOptions>();
    CLI::App *sub = parent.add_subcommand(
        "add", lrcli::tr("Add a route, or append hops to an existing one"));
    sub->add_option("model", opts->model,
                    lrcli::tr("The model name or wildcard pattern (e.g. claude-*) a client sends"))
        ->required();
    sub->add_option("--target", opts->targets,
                    lrcli::tr("provider[:model], @group[:model], or route:<name>[:model] "
                              "(repeatable, optional |policy)"))
        ->expected(-1);
    sub->add_option("--policy", opts->policy,
                    lrcli::tr("Override routing policy for this route (priority, fastest, "
                              "cheapest, round_robin, or plugin/strategy)"));
    sub->add_flag("--no-enable", opts->noEnable, lrcli::tr("Add the route disabled"));
    sub->fallthrough();
    sub->callback([&ctx, opts] { runAdd(ctx, *opts); });
}

void registerRemove(CLI::App &parent, Context &ctx) {
    auto opts = std::make_shared<ToggleOptions>();
    CLI::App *sub = parent.add_subcommand("remove", lrcli::tr("Remove a route"));
    sub->add_option("model", opts->model, lrcli::tr("The route's model name"))->required();
    sub->fallthrough();
    sub->callback([&ctx, opts] { runRemove(ctx, *opts); });
}

void registerToggle(CLI::App &parent, Context &ctx, bool enable) {
    auto opts = std::make_shared<ToggleOptions>();
    const std::string name = enable ? "enable" : "disable";
    CLI::App *sub =
        parent.add_subcommand(name, lrcli::tr(enable ? "Enable a route" : "Disable a route"));
    sub->add_option("model", opts->model, lrcli::tr("The route's model name"))->required();
    sub->fallthrough();
    sub->callback([&ctx, opts, enable] { runToggle(ctx, *opts, enable); });
}

} // namespace

void register_routes(CLI::App &root, Context &ctx) {
    CLI::App *routes = root.add_subcommand(
        "routes",
        std::string(literouter::i18n::tr("Manage routes (edits the config file, no server needed)")));
    routes->require_subcommand(1);
    routes->fallthrough();
    registerList(*routes, ctx);
    registerAdd(*routes, ctx);
    registerRemove(*routes, ctx);
    registerToggle(*routes, ctx, true);
    registerToggle(*routes, ctx, false);
}

} // namespace lrcli
