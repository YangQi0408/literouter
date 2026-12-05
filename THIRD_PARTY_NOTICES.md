# Third-party notices

`literouter` is distributed under the Apache-2.0 License (see `LICENSE`). It links
the third-party components below. This file is the attribution notice for binaries
built from this repository: every entry is a package the build resolves through
the `mcpp.lock` files, with the license terms that have to travel with the binary.

| | member |
|---|---|
| ✔ | linked into that member's binary |
| · | not part of that member |

The workspace has three members: `core`, `cli`, and `desktop`. `desktop` is the
only GUI in the product: it links core and the HuxerUI framework, and on Linux it
also loads the shared GTK/X11 closure together with one matching GNU loader/libc
pair. Those shared files remain replaceable under `lib/desktop/`; their licenses
are not changed to Apache-2.0 by being distributed with this application.
Core/CLI dependencies below are linked statically unless noted.

## Components

| Component | Version | License (SPDX) | core | cli | desktop |
|---|---|---|:---:|:---:|:---:|
| `compat.httplib` | 0.53.1 | MIT | ✔ | ✔ | ✔ |
| `nlohmann.json` | 3.12.0 | MIT | ✔ | ✔ | ✔ |
| `compat.CLI11` | 2.7.2 | BSD-3-Clause | · | ✔ | · |
| `compat.openssl` | 3.5.1 | Apache-2.0 | ✔ | ✔ | ✔ |
| `compat.zlib` | 1.3.2 | Zlib | ✔ | ✔ | ✔ |
| `literouter-js.quickjs-ng` | 0.17.0 | MIT, Unicode-3.0 | ✔ | ✔ | ✔ |
| `huxerui` | 0.5.5, rev `f52ce2e05427740d3348ccb21885c50ad290370d` | MIT | · | · | ✔ |

The console is native code now: the React, Radix, `lucide-react`, `clsx`,
`tailwind-merge`, `class-variance-authority`, `sonner` and `shadcn/ui` bundles
that earlier releases embedded in `literouter.core` left the product together
with `web/`, so none of them is in any binary built from this repository.

### Desktop Linux Runtime Components

The desktop app is the only member that loads shared libraries at run time. On
Linux the staged package carries this closure under `lib/desktop/` next to a
private loader; `scripts/stage_linux_release.py` writes the exact resolved file
list and per-file digests to `RUNTIME-LIBRARIES.json`, and refuses to package a
binary with an unresolved dependency.

| Component | Version | License |
|---|---|---|
| GTK | 4.16.13 | LGPL-2.1-or-later |
| Pango / PangoCairo / PangoFT2 | 1.52.1 | LGPL-2.1-or-later |
| GLib / GObject / GIO / GModule | 2.88.3 | LGPL-2.1-or-later |
| libsoup | 3.6.6 | LGPL-2.1-or-later |
| gdk-pixbuf | 2.44.8 | LGPL-2.1-or-later |
| Cairo / Cairo-GObject / Cairo-script-interpreter | 1.18.4 | LGPL-2.1-or-later or MPL-1.1 |
| HarfBuzz / HarfBuzz-subset | 14.4.0 | MIT |
| Graphene | 1.10.8 | MIT |
| libepoxy | 1.5.10 | MIT |
| FreeType | 2.13.2 | FTL (chosen from FTL/GPL alternatives) |
| fontconfig | 2.15.0.1 | HPND-style permissive |
| libpng | 1.6.43 | libpng-2.0 |
| libjpeg-turbo | 3.2.0 | IJG, BSD-3-Clause, zlib |
| libtiff | 4.7.2 | libtiff |
| libxkbcommon | 1.7.0 | MIT |
| Wayland client / EGL | 1.23.1 | MIT |
| libthai | 0.1.30 | LGPL-2.1-or-later |
| libdatrie | 0.2.14 | LGPL-2.1-or-later |
| fribidi | 1.0.13 | LGPL-2.1-or-later |
| util-linux (libmount, libblkid) | 2.40.2 | LGPL-2.1-or-later / BSD variants |
| libselinux | 3.11 | public domain and LGPL notices in upstream source |
| libffi | 3.4.4 | MIT |
| PCRE2 | 10.42 | BSD-3-Clause |
| libpsl | 0.23.3 | MIT |
| nghttp2 | 1.70.0 | MIT |
| expat | 2.6.2 | MIT |
| SQLite | 3.53.4 | public domain |
| pixman | 0.42.2 | MIT |
| zlib (shared) | 1.3.1 | Zlib; distinct from the static 1.3.2 above |
| GNU libc / loader / libm | upstream 2.44, xlings 2.44.3 revision 2 | LGPL-2.1-or-later, with per-file notices |
| X11 / Xext / Xcursor / Xdamage / Xfixes / Xi / Xinerama / Xrandr / Xrender / Xau / Xdmcp / XCB / xorgproto | see `RUNTIME-LIBRARIES.json` and build records | MIT/X11 and accompanying permissive notices |

HuxerUI copyright: 2026 HuxerUI contributors.
**Portions of this software are copyright © The FreeType Project
(www.freetype.org). All rights reserved.**

`scripts/stage_runtime_sources.py` publishes a corresponding-source archive
alongside each Linux binary release, named
`literouter-<tag>-linux-runtime-sources.tar.xz`. It includes GNU/GLib/util-linux/
libselinux upstream source, the xlings modifications and build/relocation scripts.
`licenses/` in the binary package contains the full applicable texts and upstream
copyright notices. Binary relocation is performed on staged copies only.
Modification and reverse engineering for debugging library modifications are
permitted; ABI-compatible shared library replacements may be installed in
`lib/desktop/`, or the application rebuilt from its Apache-2.0 source.

The source archive's `SOURCES.json` records exact source digests and payload
revisions. Repackagers must distribute the corresponding source and licenses
with equivalent access, and must update these records if the runtime changes.

## License texts

### MIT

Applies to `compat.httplib`, `literouter-js.quickjs-ng`, `nlohmann.json` and
`huxerui` (each carries `SPDX-License-Identifier: MIT`). Copyright lines:

```
cpp-httplib (compat.httplib)  Copyright (c) 2017 yhirose
QuickJS-ng                   Copyright (c) 2017-2026 Fabrice Bellard
                             Copyright (c) 2017-2024 Charlie Gordon
                             Copyright (c) 2023-2026 Ben Noordhuis
                             Copyright (c) 2023-2026 Saúl Ibarra Corretgé
nlohmann/json                 Copyright (c) 2013-2025 Niels Lohmann
huxerui                       Copyright (c) 2026 HuxerUI contributors
```

```text
The MIT License (MIT)

Copyright (c) 2017 yhirose

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in all
copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
SOFTWARE.
```

### Unicode License V3

Applies to the Unicode tables compiled into QuickJS-ng and the Unicode
Character Database tables (`GraphemeBreakProperty`, `DerivedCoreProperties`,
`emoji-data`, `DerivedBidiClass`) compiled into HuxerUI's text engine.

```text
UNICODE LICENSE V3

COPYRIGHT AND PERMISSION NOTICE

Copyright © 1991-2026 Unicode, Inc.

NOTICE TO USER: Carefully read the following legal agreement. BY
DOWNLOADING, INSTALLING, COPYING OR OTHERWISE USING DATA FILES, AND/OR
SOFTWARE, YOU UNEQUIVOCALLY ACCEPT, AND AGREE TO BE BOUND BY, ALL OF THE
TERMS AND CONDITIONS OF THIS AGREEMENT. IF YOU DO NOT AGREE, DO NOT
DOWNLOAD, INSTALL, COPY, DISTRIBUTE OR USE THE DATA FILES OR SOFTWARE.

Permission is hereby granted, free of charge, to any person obtaining a
copy of data files and any associated documentation (the "Data Files") or
software and any associated documentation (the "Software") to deal in the
Data Files or Software without restriction, including without limitation
the rights to use, copy, modify, merge, publish, distribute, and/or sell
copies of the Data Files or Software, and to permit persons to whom the
Data Files or Software are furnished to do so, provided that either (a)
this copyright and permission notice appear with all copies of the Data
Files or Software, or (b) this copyright and permission notice appear in
associated Documentation.

THE DATA FILES AND SOFTWARE ARE PROVIDED "AS IS", WITHOUT WARRANTY OF ANY
KIND, EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF
MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT OF
THIRD PARTY RIGHTS.

IN NO EVENT SHALL THE COPYRIGHT HOLDER OR HOLDERS INCLUDED IN THIS NOTICE
BE LIABLE FOR ANY CLAIM, OR ANY SPECIAL INDIRECT OR CONSEQUENTIAL DAMAGES,
OR ANY DAMAGES WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR PROFITS,
WHETHER IN AN ACTION OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION,
ARISING OUT OF OR IN CONNECTION WITH THE USE OR PERFORMANCE OF THE DATA
FILES OR SOFTWARE.

Except as contained in this notice, the name of a copyright holder shall
not be used in advertising or otherwise to promote the sale, use or other
dealings in these Data Files or Software without prior written
authorization of the copyright holder.
```

### BSD-3-Clause

Applies to `compat.CLI11`.

```text
CLI11 2.7.2 Copyright (c) 2017-2026 University of Cincinnati, developed by Henry
Schreiner under NSF AWARD 1414736. All rights reserved.

Redistribution and use in source and binary forms of CLI11, with or without
modification, are permitted provided that the following conditions are met:

1. Redistributions of source code must retain the above copyright notice, this
   list of conditions and the following disclaimer.
2. Redistributions in binary form must reproduce the above copyright notice,
   this list of conditions and the following disclaimer in the documentation
   and/or other materials provided with the distribution.
3. Neither the name of the copyright holder nor the names of its contributors
   may be used to endorse or promote products derived from this software without
   specific prior written permission.

THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS" AND
ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE IMPLIED
WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE
DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT HOLDER OR CONTRIBUTORS BE LIABLE FOR
ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES
(INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES;
LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON
ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
(INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE OF THIS
SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
```

### Zlib

Applies to `compat.zlib` (the zlib library):

```text
Copyright notice:

 (C) 1995-2026 Jean-loup Gailly and Mark Adler

  This software is provided 'as-is', without any express or implied
  warranty.  In no event will the authors be held liable for any damages
  arising from the use of this software.

  Permission is granted to anyone to use this software for any purpose,
  including commercial applications, and to alter it and redistribute it
  freely, subject to the following restrictions:

  1. The origin of this software must not be misrepresented; you must not
     claim that you wrote the original software. If you use this software
     in a product, an acknowledgment in the product documentation would be
     appreciated but is not required.
  2. Altered source versions must be plainly marked as such, and must not be
     misrepresented as being the original software.
  3. This notice may not be removed or altered from any source distribution.

  Jean-loup Gailly        Mark Adler
  jloup@gzip.org          madler@alumni.caltech.edu
```
`compat.zlib` is also the library cpp-httplib's decompression support links
against, which is why the member table above lists it for `core`.
### Apache-2.0

Applies to `compat.openssl` (OpenSSL).
The full license text is the one in `LICENSE`, which this file does not duplicate.
Required attribution:

```text
OpenSSL — Copyright 1998-2025 The OpenSSL Project Authors. All Rights Reserved.
          This product includes software developed by the OpenSSL Project
          for use in the OpenSSL Toolkit (https://www.openssl.org/).
```

OpenSSL 3.x is licensed under Apache-2.0, whose §4(d) requires a redistributor to
carry forward the notice above.
