// ROUTE constant_order:
//   1. an explicit route's target list, in the order the user wrote it —
//      failover chains are authored, not computed;
//   2. otherwise every enabled relay that advertises the model, ordered by
//      priority then weight then declaration.
//
// On top of that order sits the only dynamic input: a relay whose breaker is
// open is marked `skipped`. It stays in the list on purpose — when every
// candidate is skipped the proxy still has to try one, and "the least recently
// failed" is a better guess than "give up".
module literouter.core;

import std;

namespace literouter {

namespace {

bool matchPatternRecursive(std::string_view pattern, std::string_view text,
                           std::vector<std::string> *captures) {
    if (pattern.empty()) {
        return text.empty();
    }
    const std::size_t star = pattern.find('*');
    if (star == std::string_view::npos) {
        return pattern == text;
    }
    const std::string_view prefix = pattern.substr(0, star);
    if (!text.starts_with(prefix)) {
        return false;
    }
    const std::string_view rest_pattern = pattern.substr(star + 1);
    const std::string_view rest_text = text.substr(prefix.size());
    // Collapse consecutive '*' so pathological inputs like "***" stay linear.
    if (rest_pattern.starts_with('*')) {
        if (!matchPatternRecursive(rest_pattern, rest_text, captures)) {
            return false;
        }
        if (captures != nullptr) {
            captures->insert(captures->begin(), std::string{});
        }
        return true;
    }
    if (rest_pattern.empty()) {
        if (captures != nullptr) {
            captures->push_back(std::string{rest_text});
        }
        return true;
    }
    // Single remaining segment after '*' can be checked directly in O(1).
    if (rest_pattern.find('*') == std::string_view::npos) {
        if (rest_text.size() < rest_pattern.size() || !rest_text.ends_with(rest_pattern)) {
            return false;
        }
        if (captures != nullptr) {
            captures->push_back(
                std::string{rest_text.substr(0, rest_text.size() - rest_pattern.size())});
        }
        return true;
    }
    for (std::size_t len = rest_text.size() + 1; len > 0; --len) {
        const std::size_t split = len - 1;
        std::vector<std::string> tail_captures;
        if (matchPatternRecursive(rest_pattern, rest_text.substr(split),
                                  captures != nullptr ? &tail_captures : nullptr)) {
            if (captures != nullptr) {
                captures->push_back(std::string{rest_text.substr(0, split)});
                captures->insert(captures->end(), tail_captures.begin(), tail_captures.end());
            }
            return true;
        }
    }
    return false;
}

struct PatternScore {
    bool exact = false;
    std::size_t literal_count = 0;
    std::size_t prefix_len = 0;
    std::ptrdiff_t neg_star_count = 0;
    std::ptrdiff_t neg_index = 0;

    auto operator<=>(const PatternScore &) const = default;
};

PatternScore scorePattern(std::string_view pattern, std::size_t index) {
    const std::size_t first_star = pattern.find('*');
    const bool exact = first_star == std::string_view::npos;
    const std::size_t stars = static_cast<std::size_t>(std::ranges::count(pattern, '*'));
    return PatternScore{
        .exact = exact,
        .literal_count = pattern.size() - stars,
        .prefix_len = exact ? pattern.size() : first_star,
        .neg_star_count = -static_cast<std::ptrdiff_t>(stars),
        .neg_index = -static_cast<std::ptrdiff_t>(index),
    };
}

std::optional<std::size_t> matchEnabledRouteIndex(const AppConfig &config, std::string_view model) {
    std::optional<std::size_t> best_index;
    PatternScore best_score;
    for (std::size_t i = 0; i < config.routes.size(); ++i) {
        const auto &route = config.routes[i];
        if (!route.enabled || route.model.empty()) {
            continue;
        }
        if (!Router::matchModelPattern(route.model, model)) {
            continue;
        }
        const PatternScore score = scorePattern(route.model, i);
        if (!best_index.has_value() || best_score < score) {
            best_index = i;
            best_score = score;
        }
    }
    return best_index;
}

std::optional<std::size_t> resolveTargetRouteIndex(const AppConfig &config,
                                                   std::string_view target_route) {
    for (std::size_t i = 0; i < config.routes.size(); ++i) {
        if (config.routes[i].model == target_route) {
            return config.routes[i].enabled ? std::optional<std::size_t>{i} : std::nullopt;
        }
    }
    return matchEnabledRouteIndex(config, target_route);
}

} // namespace

const RouteConfig *AppConfig::matchRoute(std::string_view model) const {
    const auto idx = matchEnabledRouteIndex(*this, model);
    return idx.has_value() ? &routes[*idx] : nullptr;
}

bool Router::matchModelPattern(std::string_view pattern, std::string_view model) {
    return matchPatternRecursive(pattern, model, nullptr);
}

std::string Router::expandModelPattern(std::string_view pattern, std::string_view model,
                                         std::string_view target_model) {
    if (target_model.empty()) {
        return std::string{model};
    }
    if (target_model.find('*') == std::string_view::npos) {
        return std::string{target_model};
    }
    std::vector<std::string> captures;
    if (!matchPatternRecursive(pattern, model, &captures)) {
        return std::string{target_model};
    }
    std::string out;
    out.reserve(target_model.size() + model.size());
    std::size_t capture_idx = 0;
    for (const char ch : target_model) {
        if (ch == '*') {
            if (captures.empty()) {
                out.append(model);
            } else {
                const std::size_t idx = std::min(capture_idx, captures.size() - 1);
                out.append(captures[idx]);
                ++capture_idx;
            }
        } else {
            out.push_back(ch);
        }
    }
    return out;
}

Router::Router() = default;

const ProviderConfig *Router::find(std::string_view id) const {
    return config_.provider(id);
}

ProviderHealth &Router::slot(std::string_view id) {
    if (auto it = health_.find(id); it != health_.end()) {
        return it->second;
    }
    ProviderHealth fresh;
    fresh.provider = std::string{id};
    return health_.emplace(std::string{id}, std::move(fresh)).first->second;
}

std::string Router::modelKey(std::string_view provider, std::string_view model) {
    std::string key;
    key.reserve(provider.size() + model.size() + 1);
    key.append(provider);
    key.push_back('\0');
    key.append(model);
    return key;
}

void Router::setConfig(const AppConfig &config) {
    std::scoped_lock lock{mutex_};
    config_ = config;
}

const AppConfig &Router::config() const {
    return config_;
}

std::vector<Candidate> Router::candidatesFor(std::string_view model) const {
    std::scoped_lock lock{mutex_};
    const double now = nowUnix();
    std::vector<Candidate> out;

    std::set<std::string> seen;
    const auto push = [&](const ProviderConfig &provider, std::string upstream_model,
                          std::string group, std::string via_route, std::string policy, int tier,
                          std::size_t ordinal) {
        Candidate candidate;
        candidate.provider = provider.id;
        candidate.model = upstream_model.empty() ? std::string{model} : std::move(upstream_model);
        const std::string key = modelKey(candidate.provider, candidate.model);
        if (!seen.insert(key).second) {
            return;
        }
        candidate.priority = static_cast<int>(std::clamp<std::int64_t>(
            static_cast<std::int64_t>(provider.priority) * 1000 + static_cast<std::int64_t>(ordinal),
            std::numeric_limits<int>::min(), std::numeric_limits<int>::max()));
        const bool has_model_state = std::ranges::any_of(model_health_, [&](const auto &entry) {
            const auto split = entry.first.find('\0');
            return split != std::string::npos &&
                   std::string_view{entry.first.data(), split} == provider.id;
        });
        candidate.skipped = config_.server.skip_open_circuits &&
                            (circuitOpen(provider.id, candidate.model, now) ||
                             (!has_model_state && circuitOpen(provider.id, now)));
        candidate.group = std::move(group);
        candidate.via_route = std::move(via_route);
        candidate.policy = std::move(policy);
        candidate.tier = tier;
        out.push_back(std::move(candidate));
    };

    const auto expandGroup = [&](std::string_view group_name, std::string upstream_model,
                                 std::string_view via_route, std::string_view policy, int tier) {
        struct Ranked {
            const ProviderConfig *provider;
            std::size_t ordinal;
        };
        std::vector<Ranked> members;
        for (std::size_t i = 0; i < config_.providers.size(); ++i) {
            const auto &provider = config_.providers[i];
            if (!provider.enabled) {
                continue;
            }
            if (std::ranges::find(provider.groups, group_name) != provider.groups.end()) {
                members.push_back({&provider, i});
            }
        }
        if (members.empty()) {
            return;
        }
        std::ranges::sort(members, [](const Ranked &a, const Ranked &b) {
            if (a.provider->priority != b.provider->priority) {
                return a.provider->priority < b.provider->priority;
            }
            if (a.provider->weight != b.provider->weight) {
                return a.provider->weight > b.provider->weight;
            }
            return a.ordinal < b.ordinal;
        });

        std::vector<Ranked> matched;
        bool any_declared_models = false;
        for (const auto &entry : members) {
            if (!entry.provider->models.empty()) {
                any_declared_models = true;
            }
            if (std::ranges::find(entry.provider->models, upstream_model) !=
                entry.provider->models.end()) {
                matched.push_back(entry);
            }
        }
        // Prefer group relays advertising the target model; fall back to all
        // enabled members only when none of the group's relays declare a model
        // directory.
        const std::vector<Ranked> *selected = nullptr;
        if (!matched.empty()) {
            selected = &matched;
        } else if (!any_declared_models) {
            selected = &members;
        } else {
            return;
        }
        for (const auto &entry : *selected) {
            push(*entry.provider, upstream_model, std::string{group_name}, std::string{via_route},
                 std::string{policy}, tier, entry.ordinal);
        }
    };

    static constexpr std::size_t kMaxRouteDepth = 16;
    std::set<std::size_t> visiting;
    int next_tier = 0;

    const auto expandRoute = [&](auto &self, const RouteConfig &route, std::string_view active_model,
                                 std::string_view inherited_policy, std::string_view via_route) -> void {
        const std::string route_policy =
            !route.policy.empty() ? route.policy : std::string{inherited_policy};
        int direct_tier = -1;
        std::string direct_policy;

        for (const auto &target : route.targets) {
            const std::string target_policy =
                !target.policy.empty() ? target.policy : route_policy;

            if (!target.provider.empty()) {
                const auto *provider = config_.provider(target.provider);
                if (provider == nullptr || !provider->enabled) {
                    continue;
                }
                if (direct_tier < 0 || target_policy != direct_policy) {
                    direct_tier = next_tier++;
                    direct_policy = target_policy;
                }
                std::string upstream =
                    expandModelPattern(route.model, active_model, target.model);
                push(*provider, std::move(upstream), {}, std::string{via_route}, target_policy,
                     direct_tier, out.size());
            } else if (!target.group.empty()) {
                direct_tier = -1;
                const int group_tier = next_tier++;
                std::string upstream =
                    expandModelPattern(route.model, active_model, target.model);
                expandGroup(target.group, std::move(upstream), via_route, target_policy,
                            group_tier);
            } else if (!target.route.empty()) {
                direct_tier = -1;
                const auto target_idx = resolveTargetRouteIndex(config_, target.route);
                if (!target_idx.has_value() || visiting.contains(*target_idx) ||
                    visiting.size() >= kMaxRouteDepth) {
                    continue;
                }
                const auto &target_route = config_.routes[*target_idx];
                std::string delegated_model;
                if (!target.model.empty()) {
                    delegated_model = expandModelPattern(route.model, active_model, target.model);
                } else if (target_route.model.find('*') == std::string_view::npos) {
                    delegated_model = target_route.model;
                } else {
                    delegated_model = std::string{active_model};
                }
                const std::string next_via =
                    via_route.empty() ? target_route.model
                                      : std::format("{} → {}", via_route, target_route.model);
                visiting.insert(*target_idx);
                self(self, target_route, delegated_model, target_policy, next_via);
                visiting.erase(*target_idx);
            }
        }
    };

    if (const auto route_idx = matchEnabledRouteIndex(config_, model); route_idx.has_value()) {
        visiting.insert(*route_idx);
        expandRoute(expandRoute, config_.routes[*route_idx], model, {}, {});
        visiting.erase(*route_idx);
    }

    if (out.empty() && config_.server.pass_through_unknown) {
        // Rank by (priority, -weight, declaration index). Weight only breaks a
        // tie inside one priority band, which is what "same tier, prefer the
        // one I trust more" means in a hand-edited file.
        struct Ranked {
            const ProviderConfig *provider;
            std::size_t ordinal;
        };
        std::vector<Ranked> ranked;
        for (std::size_t i = 0; i < config_.providers.size(); ++i) {
            const auto &provider = config_.providers[i];
            if (!provider.enabled) {
                continue;
            }
            if (std::ranges::find(provider.models, model) != provider.models.end()) {
                ranked.push_back({&provider, i});
            }
        }
        std::ranges::sort(ranked, [](const Ranked &a, const Ranked &b) {
            if (a.provider->priority != b.provider->priority) {
                return a.provider->priority < b.provider->priority;
            }
            if (a.provider->weight != b.provider->weight) {
                return a.provider->weight > b.provider->weight;
            }
            return a.ordinal < b.ordinal;
        });
        for (const auto &entry : ranked) {
            push(*entry.provider, {}, {}, {}, {}, 0, entry.ordinal);
        }
    }

    if (std::ranges::any_of(out, [](const auto &c) { return c.skipped; })) {
        const auto expiry = [&](const Candidate &candidate) {
            const auto model = model_health_.find(modelKey(candidate.provider, candidate.model));
            if (model != model_health_.end()) return model->second.open_until_unix;
            const auto provider = health_.find(candidate.provider);
            return provider == health_.end() ? 0.0 : provider->second.open_until_unix;
        };
        // Sort only the cooling slots: retain declaration positions for healthy
        // candidates and let capability filtering still pick the right recovery
        // probe if an otherwise-healthy candidate cannot serve this endpoint.
        std::vector<Candidate> cooling;
        for (const auto &candidate : out) if (candidate.skipped) cooling.push_back(candidate);
        std::stable_sort(cooling.begin(), cooling.end(), [&](const auto &a, const auto &b) { return expiry(a) < expiry(b); });
        std::size_t index = 0;
        for (auto &candidate : out) if (candidate.skipped) candidate = std::move(cooling[index++]);
    }
    return out;
}

bool Router::windowRunning(const ProviderHealth &state, double now_unix) {
    return now_unix < state.open_until_unix;
}

bool Router::circuitOpen(std::string_view provider, double now_unix) const {
    const auto it = health_.find(provider);
    if (it == health_.end()) {
        return false;
    }
    // Only the window, not the strike count that set it: an upstream that named
    // a Retry-After gets its window on the first failure.
    return windowRunning(it->second, now_unix);
}

bool Router::circuitOpen(std::string_view provider, std::string_view model,
                         double now_unix) const {
    const auto it = model_health_.find(modelKey(provider, model));
    if (it != model_health_.end()) {
        return windowRunning(it->second, now_unix);
    }
    return false;
}

std::vector<ProviderHealth> Router::health(double now_unix) const {
    std::scoped_lock lock{mutex_};
    std::vector<ProviderHealth> out;
    out.reserve(config_.providers.size());
    for (const auto &provider : config_.providers) {
        ProviderHealth view;
        view.provider = provider.id;
        if (const auto it = health_.find(provider.id); it != health_.end()) {
            view = it->second;
        }
        bool model_seen = false;
        bool model_open = false;
        bool model_failed = false;
        bool all_models_open = true;
        for (const auto &[key, state] : model_health_) {
            const auto split = key.find('\0');
            if (split == std::string::npos ||
                std::string_view{key.data(), split} != provider.id) {
                continue;
            }
            model_seen = true;
            model_open = model_open || windowRunning(state, now_unix);
            all_models_open = all_models_open && windowRunning(state, now_unix);
            model_failed = model_failed || state.consecutive_failures > 0;
            view.consecutive_failures = std::max(view.consecutive_failures,
                                                 state.consecutive_failures);
            // The provider aggregate already includes model-scoped failures.
            if (!state.last_error.empty()) {
                view.last_error = state.last_error;
            }
            view.open_until_unix = std::max(view.open_until_unix, state.open_until_unix);
        }
        if (!provider.models.empty()) {
            for (const auto &model : provider.models) {
                const auto it = model_health_.find(modelKey(provider.id, model));
                if (it == model_health_.end() || !windowRunning(it->second, now_unix)) {
                    all_models_open = false;
                    break;
                }
            }
        }
        if (model_seen && provider.models.size() == 1 && !all_models_open) {
            // A single advertised model has the same provider-level view as
            // the legacy breaker, even when the request used a renamed alias.
            all_models_open = model_open;
        }
        if (!provider.enabled) {
            // A disabled relay is neither healthy nor failing; saying so
            // avoids a green row for something that will never be called.
            view.state = ProviderHealth::State::Unknown;
        } else if (model_seen && model_open) {
            // A provider is shown open only when every advertised model that
            // has recorded failures is currently unavailable. A healthy model
            // keeps the relay usable, so model failover remains visible.
            if (all_models_open) {
                view.state = ProviderHealth::State::Open;
                view.cooldown_remaining = std::max(0.0, view.open_until_unix - now_unix);
            } else if (model_failed) {
                view.state = ProviderHealth::State::Degraded;
            } else {
                view.state = ProviderHealth::State::Healthy;
            }
        } else if (view.consecutive_failures == 0 && !model_failed) {
            view.state = ProviderHealth::State::Healthy;
        } else if (windowRunning(view, now_unix)) {
            // The window is what makes a breaker open — a Retry-After sets one
            // on the first failure, without the strike counter ever filling.
            view.state = ProviderHealth::State::Open;
            view.cooldown_remaining = view.open_until_unix - now_unix;
        } else {
            // No window: either below the threshold, or the cooldown elapsed and
            // the next request is the probe. Reporting "degraded" rather than
            // "healthy" is honest — nothing has succeeded yet.
            view.state = ProviderHealth::State::Degraded;
            view.cooldown_remaining = 0.0;
        }
        out.push_back(std::move(view));
    }
    return out;
}

int Router::openBreakerCount(double now_unix) const {
    std::scoped_lock lock{mutex_};
    std::set<std::string> open;
    for (const auto &[id, state] : health_) {
        if (!windowRunning(state, now_unix)) {
            continue;
        }
        if (const auto *provider = config_.provider(id); provider == nullptr || !provider->enabled) {
            continue;
        }
        open.insert(id);
    }
    for (const auto &[key, state] : model_health_) {
        if (!windowRunning(state, now_unix)) {
            continue;
        }
        const auto split = key.find('\0');
        if (split == std::string::npos) {
            continue;
        }
        const auto *provider = config_.provider(std::string_view{key.data(), split});
        if (provider != nullptr && provider->enabled) {
            open.insert(std::string{key.data(), split});
        }
    }
    return static_cast<int>(open.size());
}

void Router::recordSuccess(std::string_view provider, double latency_ms, double now_unix) {
    std::scoped_lock lock{mutex_};
    auto &state = slot(provider);
    state.consecutive_failures = 0;
    state.open_until_unix = 0.0;
    state.state = ProviderHealth::State::Healthy;
    if (latency_ms > 0.0) {
        state.last_error.clear();
    }
    (void)now_unix;
}

void Router::recordSuccess(std::string_view provider, std::string_view model,
                           double latency_ms, double now_unix) {
    std::scoped_lock lock{mutex_};
    auto &state = model_health_[modelKey(provider, model)];
    state.provider = std::string{provider};
    state.state = ProviderHealth::State::Healthy;
    state.consecutive_failures = 0;
    state.open_until_unix = 0.0;
    if (latency_ms > 0.0) {
        state.last_error.clear();
    }
    auto &provider_state = slot(provider);
    provider_state.consecutive_failures = 0;
    provider_state.open_until_unix = 0.0;
    provider_state.state = ProviderHealth::State::Healthy;
    (void)now_unix;
}

void Router::recordFailure(std::string_view provider, std::string reason, double now_unix,
                           double cooldown_hint_sec) {
    std::scoped_lock lock{mutex_};
    auto &state = slot(provider);
    ++state.consecutive_failures;
    ++state.total_failures;
    state.last_error = truncateUtf8(reason, 240);
    state.state = ProviderHealth::State::Degraded;
    // A named window counts as a full strike on its own: the upstream has told
    // us when it will be ready, and the configured cooldown is the floor under
    // it (never a reason to come back sooner than the operator allowed).
    const bool asked_to_wait = cooldown_hint_sec > 0.0;
    if (asked_to_wait || (config_.server.circuit_failure_threshold > 0 &&
                         state.consecutive_failures >= config_.server.circuit_failure_threshold)) {
        state.state = ProviderHealth::State::Open;
        state.open_until_unix =
            now_unix + std::max<double>(config_.server.circuit_cooldown_sec, cooldown_hint_sec);
    }
}

void Router::recordFailure(std::string_view provider, std::string_view model,
                           std::string reason, double now_unix,
                           double cooldown_hint_sec) {
    std::scoped_lock lock{mutex_};
    auto &state = model_health_[modelKey(provider, model)];
    state.provider = std::string{provider};
    ++state.consecutive_failures;
    ++state.total_failures;
    state.last_error = truncateUtf8(reason, 240);
    state.state = ProviderHealth::State::Degraded;
    if (cooldown_hint_sec > 0.0 ||
        (config_.server.circuit_failure_threshold > 0 &&
         state.consecutive_failures >= config_.server.circuit_failure_threshold)) {
        state.state = ProviderHealth::State::Open;
        state.open_until_unix = now_unix +
            std::max<double>(config_.server.circuit_cooldown_sec, cooldown_hint_sec);
    }
    auto &provider_state = slot(provider);
    provider_state.consecutive_failures = state.consecutive_failures;
    provider_state.total_failures += 1;
    provider_state.last_error = state.last_error;
    provider_state.state = state.state;
    provider_state.open_until_unix = state.open_until_unix;
}

void Router::forget(std::string_view provider) {
    std::scoped_lock lock{mutex_};
    // `find` + `erase` rather than `erase(provider)`: the heterogeneous-erasure
    // overload is C++23 and libc++ 22 does not implement it yet, so a
    // string_view argument silently picks the (wrong) iterator overload.
    if (const auto it = health_.find(provider); it != health_.end()) {
        health_.erase(it);
    }
    for (auto it = model_health_.begin(); it != model_health_.end();) {
        const auto split = it->first.find('\0');
        if (split != std::string::npos && std::string_view{it->first.data(), split} == provider) {
            it = model_health_.erase(it);
        } else {
            ++it;
        }
    }
}

void Router::resetHealth() {
    std::scoped_lock lock{mutex_};
    health_.clear();
    model_health_.clear();
}

bool Router::retryableStatus(int status) {
    // 429 is the case this whole design exists for: a relay that is rate
    // limited right now is a relay the next hop can cover for. 408/409/425 are
    // transient by definition; the 5xx band is the upstream's own fault.
    if (status == 408 || status == 409 || status == 425 || status == 429) {
        return true;
    }
    if (status >= 500 && status <= 599) {
        return true;
    }
    return false;
}

bool Router::isCapacityErrorBody(int status, std::string_view body) {
    // Only the two statuses a relay actually abuses for this. A 404 or a 422
    // with capacity words in it is still the caller's problem, and treating it
    // as retryable would hide a genuinely wrong model id.
    if (status != 400 && status != 403) {
        return false;
    }
    if (body.empty()) {
        return false;
    }
    const std::string lower = toLower(body);

    // The caller's own mistakes win: an exhausted context window or a malformed
    // parameter must reach the user unedited even if the relay decorated it with
    // the word "limit". These markers are checked first because a body can say
    // both ("rate limit reached for a request of 200000 tokens").
    for (const std::string_view marker : {
             "context_length_exceeded",
             "context length exceeded",
             "maximum context length",
             "string_above_max_length",
             "invalid_request_error",
             "invalid request",
             "invalid_parameter",
             "invalid parameter",
             "missing required",
             "unsupported_parameter",
             "unsupported parameter",
             "unsupported_value",
             "unsupported value",
             "malformed",
         }) {
        if (lower.find(marker) != std::string::npos) {
            return false;
        }
    }

    // Capacity vocabulary. `rate limit` without the qualifiers above is the
    // relay's own throttle; `cooling down` / `model_blocked` are the account-pool
    // gateways' way of saying the same thing.
    for (const std::string_view marker : {
             "rate limit",
             "ratelimit",
             "rate_limit",
             "too many requests",
             "quota",
             "insufficient_quota",
             "capacity",
             "overloaded",
             "model_unavailable",
             "model_blocked",
             "cooling down",
             "cooldown",
             "no available",
             "try again later",
             "temporarily unavailable",
         }) {
        if (lower.find(marker) != std::string::npos) {
            return true;
        }
    }
    return false;
}

} // namespace literouter
