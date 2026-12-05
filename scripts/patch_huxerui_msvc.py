#!/usr/bin/env python3
"""Apply HuxerUI/HuxerUI#219 to a fetched checkout, for CI only.

windows-latest moved its MSVC STL from 14.51 to 14.52.37025. There a defaulted
operator== makes a 24-byte type trivially equality comparable, so
std::ranges::find over a vector of it goes through MSVC's _Find_vectorized,
whose static_assert admits only 1/2/4/8-byte elements. HuxerUI 0.5.5 declares
exactly that shape on detail::NodeExtensionHandle, so its own sources fail to
compile before literouter's code is reached.

Spelling the comparison out keeps the semantics and drops the type out of the
vectorized path. That is the whole of the upstream pull request; this script
exists so the Windows leg of CI can be green while the pinned rev is still
0.5.5, and it is meant to be deleted once that rev contains the fix.

Run it after `mcpp fetch -p desktop`, which is what puts the checkout under
~/.mcpp/git.
"""

from __future__ import annotations

import pathlib
import sys

OLD = '  bool operator==(const NodeExtensionHandle&) const = default;'

NEW = '''  bool operator==(const NodeExtensionHandle& other) const noexcept {
    return node_identity == other.node_identity && extension_index == other.extension_index &&
           descriptor == other.descriptor;
  }'''


def main() -> int:
    roots = sorted(pathlib.Path.home().glob('.mcpp/git/*/include/huxerui/modifier.h'))
    if not roots:
        print('no HuxerUI checkout under ~/.mcpp/git; did `mcpp fetch -p desktop` run?',
              file=sys.stderr)
        return 1

    patched = 0
    for path in roots:
        text = path.read_text(encoding='utf-8')
        if OLD not in text:
            continue
        path.write_text(text.replace(OLD, NEW), encoding='utf-8')
        patched += 1
        print(f'patched {path}')

    if patched == 0:
        # Reaching this means the checkout no longer carries the defaulted
        # operator==. That is the upstream fix arriving, so the temporary step
        # is no longer needed rather than broken.
        print('the checkout has no defaulted NodeExtensionHandle::operator==; '
              'the pinned rev probably contains the upstream fix, so delete this step',
              file=sys.stderr)
        return 1

    return 0


if __name__ == '__main__':
    raise SystemExit(main())
