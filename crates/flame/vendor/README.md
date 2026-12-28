# FLAME, vendored

[FLAME](https://github.com/marcoarment/flame) is Marco Arment's tuning of the
[LAME](https://lame.sourceforge.io/) MP3 encoder. These are its library sources, unmodified,
from commit `7f495df1fab3872e51bdd28ddcdc6dec3a5777c1` (2026-12-20, LAME 4.1 beta 1):
`lame/libmp3lame/`, `lame/libmp3lame/vector/` `lame/include/lame.h`, and `lame/mpglib/mpglib.h`, the decoder's
header (the decoder itself is left out). FLAME's changes to LAME
are noted at the top of each file it changed.

License: LGPL, version 2 or later (`COPYING`). Hindsight links it statically and is itself
GPL-3.0-or-later, with this source in the same repository.

`config.h` is Hindsight's, not FLAME's: what `./configure --disable-decoder` finds on macOS, for
both architectures in one file.

To update: copy the same three folders from a newer commit, change the commit above, rerun
`./configure` for `arm64` and `x86_64` to check `config.h`, and run `cargo test -p hindsight-flame`
(with `--target x86_64-apple-darwin` too).
