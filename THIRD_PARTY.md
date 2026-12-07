# Third-Party Components & Licenses

This project (`veradroid-reading-ticket` / `vd-ticket`) is licensed under the **GNU General Public License v3.0 or later (`GPL-3.0-or-later`)** (see [LICENSE](LICENSE)).

The following third-party source files are bundled under `vd-ticket-kit/v2/third_party/` to allow self-contained offline cross-compilation:

| Component | Version | Local Path | License | Upstream |
| --- | --- | --- | --- | --- |
| SQLite Amalgamation | 3.49.1 | `vd-ticket-kit/v2/third_party/sqlite3.c`, `sqlite3.h` | Public Domain | https://www.sqlite.org/copyright.html |
| stb_image | v2.34 | `vd-ticket-kit/v2/third_party/stb_image.h` | Public Domain / MIT (dual-licensed) | https://github.com/nothings/stb |
| stb_truetype | v1.28 | `vd-ticket-kit/v2/third_party/stb_truetype.h` | Public Domain / MIT (dual-licensed) | https://github.com/nothings/stb |

## Runtime Integrations (Not Bundled)

- **VeraDroid** (`saver_try_hook()` screensaver contract, see [xyc0677/veradroid#54](https://github.com/xyc0677/veradroid/issues/54)): https://github.com/xyc0677/veradroid
- **WeRead Ink Edition** (`com.tencent.weread.eink`): Accessed strictly read-only at screen-lock time on the user's own device (local SQLite databases and local Source Han Sans font file; no font or app binaries are redistributed in this repository).
