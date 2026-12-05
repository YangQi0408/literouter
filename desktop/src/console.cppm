// Pure request/response logic for the native console: no sockets, no widgets.
//
// Everything here is a function of (path, status, body), so it can be tested
// without a window or a gateway. The transport lives in app.cppm; keeping the
// two apart is what lets these functions be tested on a machine with no display.
module;
#include <nlohmann/json.hpp>

export module literouter.console;
import std;

export namespace lrdesktop {

using Json = nlohmann::json;

struct Label {
    const char *en;
    const char *zh;
};

constexpr std::array pages{
    Label{"Overview", "概览"}, Label{"Providers", "中转站"}, Label{"Routes", "路由"},
    Label{"Logs", "日志"},     Label{"Plugins", "插件"},     Label{"Settings", "设置"}};

// The language is resolved once: a window that switched mid-run would need a
// re-composition hook this console has no other reason to carry.
bool chinese();
const char *tr(Label label);

struct Metric {
    std::string label;
    std::string value;
};

struct Provider {
    std::string id;
    std::string name;
    std::string base_url;
    std::string api_key_source;
    std::vector<std::string> models;
    int priority = 100;
    int weight = 1;
    bool enabled = false;
};

struct RouteTarget {
    std::string provider;
    std::string model;
};

struct Route {
    std::string model;
    std::string policy;
    std::vector<RouteTarget> targets;
    bool enabled = false;
};

struct LogLine {
    std::string time;
    std::string kind;
    std::string model;
    std::string provider;
    std::string status;
    std::string level;
};

struct Plugin {
    std::string id;
    std::string login_status;
    std::string login;   // "codex" | "oauth2_pkce" | empty
    std::string error;
    bool enabled = false;
};

// One page's worth of parsed state. `valid` is false when the body was not the
// shape this page expects — a different response is a different problem from an
// empty one, and the window says so rather than drawing a blank table.
struct PageData {
    int status = 0;
    bool valid = false;
    std::string error;
    std::vector<Metric> metrics;
    std::vector<Provider> providers;
    std::vector<Route> routes;
    std::vector<LogLine> logs;
    std::vector<Plugin> plugins;
    std::string config_path;
    // The redacted config exactly as the gateway sent it. An edit re-sends this
    // document with the changed field, so every secret the server withheld
    // stays withheld: the server keeps the stored value for an empty secret.
    std::string config_json;
};

// `page` indexes `pages`; the paths are the admin endpoints each page reads.
std::string_view pagePath(std::size_t page);

PageData parsePage(std::size_t page, int status, std::string_view body);

// ── probe ───────────────────────────────────────────────────────────────────

// One provider's probe report as a line of text, or why there is none.
std::string formatProbe(int status, std::string_view body);

// The JSON body of a probe request. Escaped, not concatenated: an id is user
// input and may contain a quote.
std::string probeRequest(std::string_view id);

// ── editing ─────────────────────────────────────────────────────────────────

// A config document with one provider's editable fields replaced. `json` is the
// redacted document from GET /config; the result is what PUT sends.
// Returns the original text and sets `error` when the document is not a config.
std::string editProvider(std::string_view json, std::size_t index, std::string_view name,
                         bool enabled, std::string &error);

// "Save refused" arrives as a validation report, not an error object.
std::string formatSaveReply(int status, std::string_view body);

// ── automatic model mapping ─────────────────────────────────────────────────

struct MappingTarget {
    std::string provider;
    std::string model;
    bool selected = false;
};

struct MappingProposal {
    std::string key;
    std::string model;
    bool selected = true;
    std::vector<MappingTarget> targets;
};

struct MappingPreview {
    std::vector<MappingProposal> proposals;
    std::size_t skipped = 0;
};

// Groups the model spellings that name one model, so a route can be offered for
// each group. Never rewrites a target: each target keeps the relay's own id.
MappingPreview buildMappingPreview(const std::vector<Provider> &providers,
                                   const std::vector<Route> &routes);

std::vector<Route> mappingRoutes(const std::vector<MappingProposal> &proposals);

// A conflict is reported before anything is written, including edited names.
std::string mappingIssue(const std::vector<MappingProposal> &proposals,
                         const std::vector<Route> &existing);

// Appends the selected proposals to the document's routes. Returns the original
// text and sets `error` when the document or the selection is not usable.
std::string applyMapping(std::string_view json, const MappingPreview &preview,
                         std::string &error);

// ── plugin login ────────────────────────────────────────────────────────────

std::string loginStartRequest(std::string_view provider);
std::string loginCompleteRequest(std::string_view id, std::string_view callback);
std::string loginCancelRequest(std::string_view id);

// The authorize URL a started login wants the operator to open, or why there is
// none. `id` receives the login identifier the complete/cancel calls need.
struct LoginReply {
    std::string id;
    std::string url;
    std::string status;
    std::string error;
};
LoginReply parseLoginReply(int status, std::string_view body);

// ── helpers shared with the tests ───────────────────────────────────────────

// "1.2k", "3.4M"; the same table the console's tiles and the CLI use.
std::string humanCount(std::uint64_t value);
std::string humanMillis(double ms);

} // namespace lrdesktop
