-- Engine only: quickjs-libc would add host I/O to the plugin runtime.
package = {
    spec = "1",
    namespace = "literouter-js",
    name = "quickjs-ng",
    description = "QuickJS-ng for literouter (engine only)",
    licenses = {"MIT", "Unicode-3.0"},
    repo = "https://github.com/quickjs-ng/quickjs",
    type = "package",
    xpm = {
        linux = { ["0.17.0"] = {
            url = "https://github.com/quickjs-ng/quickjs/archive/refs/tags/v0.17.0.tar.gz",
            sha256 = "559bc4c420475e55c7ab4510adbc562f55d7524d75e8e89d79ce4bb02f5687d9",
        } },
        macosx = { ["0.17.0"] = {
            url = "https://github.com/quickjs-ng/quickjs/archive/refs/tags/v0.17.0.tar.gz",
            sha256 = "559bc4c420475e55c7ab4510adbc562f55d7524d75e8e89d79ce4bb02f5687d9",
        } },
        windows = { ["0.17.0"] = {
            url = "https://github.com/quickjs-ng/quickjs/archive/refs/tags/v0.17.0.tar.gz",
            sha256 = "559bc4c420475e55c7ab4510adbc562f55d7524d75e8e89d79ce4bb02f5687d9",
        } },
    },
    mcpp = {
        language = "c++23",
        import_std = false,
        c_standard = "c11",
        include_dirs = {"quickjs-0.17.0/mcpp/include"},
        cflags = {"-std=gnu11", "-funsigned-char", "-D_GNU_SOURCE", "-DQUICKJS_NG_BUILD",
                  "-D_CRT_SECURE_NO_WARNINGS", "-D_CRT_NONSTDC_NO_DEPRECATE"},
        sources = {"*/dtoa.c", "*/libregexp.c", "*/libunicode.c", "*/quickjs.c"},
        generated_files = {
            ["quickjs-0.17.0/mcpp/include/quickjs.h"] = '#include "../../quickjs.h"\n',
        },
        linux = { ldflags = {"-lm", "-lpthread"} },
        macosx = { ldflags = {"-lm"} },
        targets = { ["quickjs-ng"] = { kind = "lib" } },
        deps = {},
    },
}
