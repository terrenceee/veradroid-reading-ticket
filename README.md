# VeraDroid Reading Ticket（阅读书票屏保扩展包）

A zero-intrusion, offline-first reading screensaver extension for **Kindle + [VeraDroid](https://github.com/xyc0677/veradroid) + WeRead Ink Edition**.  
专为 Kindle（已验证 PW4）上的 VeraDroid + 微信读书墨水屏版打造的零侵入阅读书票锁屏扩展包，基于 VeraDroid 官方 `saver_try_hook()` 契约运行（见 [xyc0677/veradroid#54](https://github.com/xyc0677/veradroid/issues/54)），不改写任何系统脚本，支持自动更新。

---

## 核心特性

- **接入官方契约，不改 `sleep.sh`**：放置 `$VD/screensaver/hook.sh` 即可生效，无需修改 VeraDroid 原生 `boot/lib/sleep.sh`，放心保持 `autoupdate=auto`。
  - *注：针对 VeraDroid `0.9.57` 中透明息屏下 `saver_try_hook()` 早于 `saver_restore_page` 执行的时序，`hook.sh` 内置了一段轻量兼容逻辑（通过 `/dev/shm/veradroid/kfb/epd.fifo` 发送 `REDRAW` 并以 `trap` 保护 `ctl/sleep`）；当上游 `sleep.sh` 修复后会自动探测并跳过。*
- **零后台耗电 & 只读安全**：仅在锁屏瞬间触发静态 C 引擎 `vd-ticket`（限时 5 秒），只读解析微信读书本地数据库（支持 WAL tmpfs 安全拷贝），不修改任何读书数据，无常驻后台服务。
- **失败静默回退**：输出自动做非空与 PNG 头校验，超时或异常时由 VeraDroid 静默回退至原生屏保，不影响正常息屏。
- **三种版式可选**：
  - `receipt`：**极简小票（READ RECEIPT）** — 含书名、作者、封面、实时字数阅读进度条、章节名、本次/本机阅读摘要与底部条码；
  - `card`：**阅读卡片**；
  - `ticket`：**经典书票**。
- **独立「书票设置」App**：纯原生黑白高对比界面（`TicketSettings.apk`，约 16 KB，无联网权限、无后台服务），可直接切换样式、尺寸（L/M/S）、位置、背景模式（半透阅读页 / 纯黑 / 必应壁纸）、遮罩透明度与封面缓存淘汰策略。
- **本机阅读时长估算（纯本地，无账号 Key 联网）**：通过独立账本 `reading_ledger.dat` + 真阅读门控（检测翻页 `WRBook.lastRead.updateTime` 或 `BookExtra.readingTime` 增量、3 分钟挂机封顶）剔除桌面停留与测试亮屏。
  - *已知局限*：本机阅读时长属于本地估算值——多端同步引起的 `BookExtra.readingTime` 突增会被墙上时钟上限钳制丢弃；极短会话或锁屏瞬间微信读书尚未落盘时可能计为 `0`；不含其他设备或纯听书时长。

---

## 环境要求与已知依赖

- **设备**：Kindle Paperwhite 4（1072×1448，ARMv7 `cortex-a9` 已实机验证；其他分辨率机型需调整 `vd-ticket.c` 中的 `SCR_W` / `SCR_H` 并重新编译）。
- **VeraDroid**：需包含官方 `saver_try_hook()` 契约的版本（见 [xyc0677/veradroid#54](https://github.com/xyc0677/veradroid/issues/54)，已验证 `0.9.57`）。安装前可用以下命令自查你的 VeraDroid 是否已包含该契约：
  ```sh
  grep -n saver_try_hook /Volumes/Kindle/veradroid/boot/lib/sleep.sh
  ```
- **阅读应用与字体**：微信读书墨水屏版（`com.tencent.weread.eink`）。引擎直接复用其内置字体 `files/source_han_sans_cn_regular.ttf`（只读 `mmap`，零额外字体内存占用；若未来应用变更字体路径，可通过配置项 `FONT` 手动指定）。
- **封面自动下载**：`hook.sh` 在后台异步调用 Kindle 宿主 `curl` 下载新书封面（仅在无本地缓存时触发，不阻塞锁屏；离线时自动跳过并正常渲染无封面版式）。

---

## 快速安装（USB 拷贝 3 个文件）

将 Kindle 通过 USB 连接电脑（macOS 挂载在 `/Volumes/Kindle`），下载并解压发行包 `veradroid-reading-ticket-v0.0.1.zip`，按如下路径放入 Kindle 根目录下的 `veradroid/`：

```text
Kindle 根目录/
└── veradroid/
    ├── screensaver/
    │   └── hook.sh              # 官方屏保钩子脚本（需可执行权限 chmod +x）
    ├── state/
    │   └── ticket/
    │       └── vd-ticket        # ARM 静态编译渲染引擎（需可执行权限 chmod +x）
    └── apps/
        └── TicketSettings.apk   # 独立「书票设置」App（重启进 VeraDroid 自动安装）
```

> **提示**：
> 1. 拷完后执行 `sync` 并安全弹出 Kindle。
> 2. 重启进入 VeraDroid 后，桌面会自动安装 **「书票设置」**；打开后可按喜好选择 **极简小票 + 大 (L) + 居中** 等参数并点击保存，下次锁屏即刻生效。
> 3. 保持 `veradroid/autoupdate` 为 `auto`，升级 VeraDroid 不会覆盖 `screensaver/hook.sh`。

---

## 配置项说明

「书票设置」App 会将配置原子写入 Android 共享目录 `/sdcard/Screensaver/vd-ticket.conf`（宿主对应 `$SYS/data/media/0/Screensaver/vd-ticket.conf`），覆盖默认配置 `veradroid/state/ticket/config.conf`。主要配置键如下：

| 配置项 | 默认值 | 说明 |
| --- | --- | --- |
| `ENABLED` | `1` | `1` 启用书票屏保，`0` 关闭（回退原生屏保） |
| `STYLE` | `card` | 版式：`receipt`（极简小票） / `card`（阅读卡片） / `ticket`（经典书票） |
| `BG` | `reading` | 背景：`reading`（半透阅读页） / `black`（纯黑） / `bing`（自定义灰度底图，需自备 `bing.raw`，见下方） |
| `SIZE` | `M` | 尺寸：`L` / `M` / `S` |
| `POS` | `br` | 位置：`tl` / `tc` / `tr` / `ml` / `center` / `mr` / `bl` / `bc` / `br` / `top` / `bottom` / `custom` |
| `BG_OPACITY` | `200` | 半透阅读页遮罩透明度（`0`–`255`，推荐 `190`–`230`） |
| `ALPHA_MODE` | `blend` | 透明合成方式：`blend` / `bayer` |
| `TZ_OFFSET_H` | `8` | 时区偏移小时数（默认 UTC+8） |
| `CACHE_KEEP` | `20` | 封面缓存自动淘汰时至少保留最近阅读的 N 本书 |
| `CACHE_DAYS` | `30` | 自动清理超过 N 天未读的旧封面（`0` 表示不按天数清理） |
| `FONT` | 微信读书内置思源黑体 | 自定义 TTF 字体绝对路径（可选） |
| `DEBUG_DURATION` / `DEBUG_TODAY` / `DEBUG_BATT` | `-1`（关闭） | 离线渲染测试用覆盖值（分钟 / 分钟 / 电量百分比） |

### 关于 `BG=bing` 自定义背景图（`bing.raw`）

发行包**不包含** `bing.raw`。如需使用 `BG=bing`，请将任意图片转换为 **1072×1448、无文件头、8-bit 灰度裸图**（产物大小应严格为 **`1,552,256` 字节**），放入 `veradroid/state/ticket/bing.raw`。例如使用 Python（Pillow）一行生成：

```sh
python3 -c 'from PIL import Image, ImageOps; open("bing.raw", "wb").write(ImageOps.fit(Image.open("input.jpg").convert("L"), (1072, 1448)).tobytes())'
```

---

## 故障排查

- **装完锁屏没变化（仍显示原生屏保）**：
  1. 先运行 `grep -n saver_try_hook /Volumes/Kindle/veradroid/boot/lib/sleep.sh`，确认你的 VeraDroid 版本已合入官方钩子契约；
  2. 确认 `veradroid/screensaver/hook.sh` 和 `veradroid/state/ticket/vd-ticket` 具备可执行权限（`chmod +x`）；
  3. 确认已在「书票设置」中开启启用开关，且在微信读书里打开过至少一本书。

---

## 从源码构建与打包

### 1. 交叉编译 `vd-ticket`（ARMv7 `cortex-a9` 静态二进制）

需要安装 [Zig](https://ziglang.org/)（macOS 可用 `brew install zig`）：

```sh
./scripts/build-pw4.sh
```

产物输出在 `vd-ticket-kit/v2/vd-ticket-pw4`（静态链接 musl，已 strip，无额外动态库依赖）。

### 2. 编译 `TicketSettings.apk`

需要 OpenJDK 17 与 Android SDK（`android-25` + `build-tools`，可通过 `ANDROID_SDK_DIR` 和 `JAVA_HOME` 指定路径）：

```sh
./vd-ticket-kit/apk/build-apk.sh
```

产物输出在 `vd-ticket-kit/apk/TicketSettings.apk`。  
*签名提示*：首次构建会在本地自动生成 `vd-ticket-kit/apk/debug.keystore`（已由 `.gitignore` 忽略）。不同机器自行编译产生的签名不同，若覆盖安装官方发行包里的 APK，需先卸载旧版「书票设置」再安装自编译版。

### 3. 生成社区发行压缩包

```sh
./scripts/package-release.sh v0.0.1
```

会在 `dist/veradroid-reading-ticket-v0.0.1.zip` 生成包含 `veradroid/` 目录结构、说明文档与许可证的完整安装包。

---

## 卸载与回退

1. 删除 Kindle 上的 `veradroid/screensaver/hook.sh` 即可立即恢复 VeraDroid 原生屏保；
2. 如需彻底清理数据，删除 `veradroid/state/ticket/` 并在 VeraDroid 内卸载「书票设置」App。

---

## 许可证与致谢

- 本项目以 **GNU General Public License v3.0 or later（GPL-3.0-or-later）** 开源，详见 [LICENSE](LICENSE)。
- 捆绑的第三方组件（SQLite Amalgamation、stb_image、stb_truetype）归属与许可详见 [THIRD_PARTY.md](THIRD_PARTY.md)。
- 感谢 [VeraDroid](https://github.com/xyc0677/veradroid) 上游作者合入通用 `saver_try_hook()` 外部屏保渲染契约，让社区扩展包能够与主线彻底解耦。
- 感谢 KOReader 社区的 [月读（AnkioTomas/moon）](https://github.com/AnkioTomas/moon) 插件在锁屏书票 / 极简阅读小票设计思路上提供的灵感启发（本项目为面向 VeraDroid + 微信读书的独立 C/Java 重写实现）。
