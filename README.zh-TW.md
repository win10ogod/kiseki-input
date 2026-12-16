# Kiseki Input（奇蹟輸入）

[English](README.md) | [繁體中文](README.zh-TW.md) | [简体中文](README.zh-CN.md) | [安全性說明](SECURITY.md) | [安裝指南](docs/install.md) | [CUA 整合](docs/cua.md) | [開發路線圖](docs/roadmap.md)

**專為 AI Agent 與開發者打造的本地優先原生 C++ 桌面自動化 CLI。**

Kiseki Input 將精準鍵盤滑鼠輸入、Windows 可選驅動級輸入（`IbInputSimulator`）、高速截圖與 60 FPS 連拍、非視覺 UI 樹觀察、可重播 JSON 巨集、Agivar 風格教學錄製、Linux 隔離 `Xvfb` 背景桌面，以及可選的 [Cua Driver](https://github.com/trycua/cua) 整合進單一輕量執行檔——同時內建**嚴格的本地安全邊界**與零雲端遙測。

---

## 為什麼選擇 Kiseki Input？

- **單一輕量原生 C++ 執行檔，跨 Windows / macOS / Linux** — 不需要龐大的 Electron 執行環境，核心自動化不依賴脆弱的 Python GUI 套件堆疊。
- **明確且對 AI Agent 友善的操作模式（`kiseki modes --json`）** — 清楚區分前景輸入／截圖、非搶焦點指定視窗截圖、Linux 隔離 `Xvfb` 桌面、非視覺 UI 觀察（`Windows UIA` / `macOS AX`）與 Cua Driver 目標路由，避免 Agent 誤用桌面截圖去驗證背景操作。
- **預設加固的 Windows 驅動級輸入** — 保留可選的 `IbInputSimulator.dll` 驅動後端，且嚴格限定僅從執行檔同目錄載入（防範 DLL 搜尋路徑劫持），未安裝時自動透明退回 Windows `SendInput`。
- **不用上傳幾 GB 影片也能教會 AI Agent** — `kiseki teach record` 透過原生系統事件掛鉤與關鍵影格錨點，輸出精簡可檢視的教學包（`actions.json`、`timeline.json`、`keyframes/`、`SKILL.md`），可直接編譯為可重用的 Agent Skill。
- **預設即安全與透明可信** — 內建 WebUI **僅供設定編輯與本地檢視**，預設只監聽 loopback，並具備每次啟動隨機 256-bit CSRF Token、`Host`/`Origin`/`Sec-Fetch-Site` 檢查與嚴格 CSP 標頭。完整威脅模型請見 [SECURITY.md](SECURITY.md)。
- **誠實回報平台能力與限制** — 透過 `kiseki capabilities` 與 `kiseki doctor` 明確回報驅動、後端與系統權限狀態，絕不假裝每個系統或遊戲都表現一致。

---

## 實測展示

以下 GIF 皆由實際 CLI 執行錄製：Windows 展示於可見桌面執行巨集；Linux 執行於隔離的 `Xvfb` `DISPLAY`；macOS 透過可選 Cua Driver 後端（`kiseki background cua`）操作，過程中 Safari 維持在最前景且實體游標未移動。

| 記事本巨集輸入 | 小畫家滑鼠繪圖巨集 | 心跳通知 |
| --- | --- | --- |
| ![Kiseki CLI typing text into Notepad](docs/assets/demos/notepad-unicode.gif) | ![Kiseki CLI drawing a heart in Paint](docs/assets/demos/paint-macro.gif) | ![Kiseki heartbeat notification](docs/assets/demos/heartbeat-notification.gif) |

| Linux 隔離 `Xvfb` DISPLAY | macOS CUA 背景操作 |
| --- | --- |
| ![Kiseki Linux isolated Xvfb background desktop demo](docs/assets/demos/linux-isolated-display.gif) | ![Kiseki macOS CUA background TextEdit demo](docs/assets/demos/macos-cua-background.gif) |

---

## 安全性與信任設計一覽

桌面自動化工具涉及高權限系統介面，因此 Kiseki Input 在設計上預設採用最小權限與縱深防禦，讓任何人都能安心檢查並放心使用：

| 層面 | 安全保護機制 |
| --- | --- |
| **內建 WebUI（`kiseki config-ui`）** | 僅開放設定介面（`GET/PUT /api/config`、`GET /api/capabilities`），**完全沒有**輸入、截圖、通知、執行或 Shell API。預設僅監聽 loopback（開放區網須明確加 `--allow-non-loopback`），內建每次啟動 256-bit CSPRNG CSRF Token、`Host`/`Origin`/`Sec-Fetch-Site` 防護、嚴格 CSP，且前端零 `innerHTML` 注入點。 |
| **Windows 驅動 DLL（`IbInputSimulator.dll`）** | 程式啟動即呼叫 `SetDefaultDllDirectories`，並透過 `LoadLibraryExW(..., LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR \| LOAD_LIBRARY_SEARCH_SYSTEM32)` 嚴格僅從 `kiseki.exe` 同目錄載入。驅動輸入絕非安全或反作弊繞過工具。 |
| **Linux 隔離背景桌面（`Xvfb`）** | 每次啟動自動產生 128-bit CSPRNG `MIT-MAGIC-COOKIE-1` Xauthority 檔案（權限 `0600`）並以 `-auth` 啟動，狀態目錄採每 UID `0700` 與 `flock` 鎖定，停止前核對 PID 與行程啟動時間。 |
| **隱私與本地檔案保護** | 零遙測、零雲端上傳。設定檔與錄製狀態採原子寫入、`0600` 權限並拒絕符號連結（symlink）。內建 Skill 腳本封鎖路徑逃逸與符號連結，對未受信任的錄製文字進行圍欄隔離以防 Prompt Injection，且絕不自動執行工作目錄內未受信任的 `build/` 執行檔。 |
| **可選 Cua Driver 整合** | 自動安裝強制 HTTPS-only 與 TLS 1.2+、先下載至私有暫存目錄再執行（絕不 `curl \| bash`）、Windows 明確定位 System32 PowerShell、全程以原生行程建立（無 Shell 解析），並提供完整關閉與鎖定選項（`KISEKI_CUA_AUTO_UPDATE=0`、`KISEKI_CUA_DRIVER`、`CUA_DRIVER_RS_VERSION`）。 |
| **發行套件完整性** | 五大平台皆由 GitHub Actions 自動建置與測試，每個安裝包皆附帶 `.sha256` 校驗檔並在釋出前驗證，且工作流程拒絕覆寫已公開發布的 Release。 |

詳細威脅模型、校驗方式與漏洞回報流程請參閱 [SECURITY.md](SECURITY.md)。

---

## 安裝

前往 [GitHub Releases](https://github.com/win10ogod/kiseki-input/releases) 下載對應作業系統與 CPU 架構的安裝包或免安裝壓縮檔：

| 系統 | 建議安裝包 | 免安裝壓縮檔 |
| --- | --- | --- |
| Windows 10/11 x64 | `KisekiInput-*-Windows-AMD64.exe` | `.zip` |
| macOS 14+（Apple Silicon） | `KisekiInput-*-Darwin-arm64.pkg` | `.tar.gz` |
| macOS 14+（Intel） | `KisekiInput-*-Darwin-x86_64.pkg` | `.tar.gz` |
| Linux x64（Ubuntu 22.04+ / Debian） | `KisekiInput-*-Linux-x86_64.deb` | `.tar.gz` |
| Linux arm64（Ubuntu 22.04+ / Debian） | `KisekiInput-*-Linux-aarch64.deb` | `.tar.gz` |

每個發行檔旁都有 `.sha256` 校驗檔，安裝前請先核對雜湊值（詳見 [SECURITY.md](SECURITY.md#6-release-integrity--verification) 與 [詳細安裝指南](docs/install.md)；安裝包內亦附帶離線引導 `share/kiseki/install.html`）。

### 60 秒快速體驗

```bash
# 1. 檢查版本、驅動能力與操作模式（純唯讀，不觸發 GUI 操作）
kiseki --version
kiseki doctor
kiseki modes --json
kiseki capabilities

# 2. 列出視窗並以非視覺方式觀察 UI 結構
kiseki target list
kiseki observe ui --target-title "Notepad" --provider auto

# 3. 擷取桌面截圖或 60 FPS 連拍
kiseki screenshot desktop --output screenshot.bmp
kiseki screenshot burst --directory frames --prefix frame --frames 8 --fps 60

# 4. 驗證 JSON 巨集
kiseki macro validate --file docs/assets/demos/demo-notepad-unicode.json

# 5. 錄製供 AI Agent 使用的精簡教學包（再次執行同一命令即可停止並封裝）
kiseki teach record --output artifacts/teach/save-flow --frame-interval-ms 500 --text "開啟設定並儲存變更"
kiseki teach record

# 6. 啟動僅限本機 loopback 的設定與教學包檢視 WebUI
kiseki config-ui
```

> 若從原始碼建置且尚未將 `kiseki` 加入 `PATH`，可直接執行建置產物路徑（例如 Windows 多組態建置為 `build/Debug/kiseki.exe`）。

---

## 跨平台能力矩陣

| 能力 | Windows (x64) | Linux (X11 / Xvfb / Wayland) | macOS 14+ (arm64 / x64) |
| --- | --- | --- | --- |
| **全域輸入** | `SendInput` + 可選 `IbInputSimulator.dll` 驅動後端 | 原生 X11 / XTest（Wayland 原生不開放全域輸入） | Quartz `CGEvent`（需「輔助使用」權限） |
| **截圖與連拍** | D3D11 Desktop Duplication / GDI / `PrintWindow` | X11 `XGetImage`；Wayland 透過 XDG Desktop Portal 擷取桌面 | ScreenCaptureKit（需「螢幕錄製」權限） |
| **結構化 UI 觀察** | Windows UI Automation（`--provider uia`）+ 視窗樹 | 視窗樹（`--provider window-tree`） | macOS Accessibility/AX（`--provider ax`）+ 視窗樹 |
| **原生背景操作** | 非搶焦點 `background window screenshot`；支援接受 Win32 訊息的視窗輔助輸入 | 具備 Xauthority 認證的隔離 `Xvfb` 桌面（`background desktop ...`）+ X11 視窗事件 | 目前登入桌面原生 API + 可選 CUA 後端 |
| **可選 Cua Driver（`background cua`）** | 互動桌面 session 中的原生 Windows `cua-driver` | 圖形 session 中的原生 Linux `cua-driver` | 原生 macOS `CuaDriver.app`（需輔助使用與螢幕錄製權限） |
| **教學錄製事件來源** | 原生 Win32 Hooks + 關鍵影格 | X11 RECORD 擴充 + 關鍵影格 | Quartz Event Taps + 關鍵影格 |

### 重要邊界聲明

- **所有實際操作僅能透過 CLI 執行。** WebUI 只能讀寫設定並透過瀏覽器本地 File API 檢視教學包，無法觸發輸入、截圖、通知、背景服務或啟動外部程式。
- **遊戲類程式邊界：** 遊戲類程式在平台擷取後端允許時支援針對性高速截圖；背景鍵鼠僅適用於接受系統視窗訊息或公開自動化介面的目標程式（Game-class programs support targeted high-speed screenshot where available; background keyboard/mouse only works for targets that accept system window messages or public automation interfaces）。
- **驅動級輸入不是繞過機制。** Windows 上的 `IbInputSimulator.dll` 仍受限於已安裝驅動、作業系統 session、UIPI 權限邊界與目標應用程式本身。Windows 驅動級輸入架構與生態比較（含 Microsoft VHF / UMDF2 與簽章 `uiAccess`）請見 [docs/roadmap.md](docs/roadmap.md)。

---

## 操作模式與驗證對照

執行 `kiseki modes` 或 `kiseki modes --json` 可讓 Agent 取得一致的動作與驗證配對：

| 需求 | 命令系列 | 背景執行？ | 驗證方式 |
| --- | --- | --- | --- |
| 目前桌面的打字、點擊、拖曳 | `kiseki input ...` | 否 | `kiseki screenshot desktop` 或 `kiseki screenshot window` |
| 目前桌面的單張截圖或 60 FPS 連拍 | `kiseki screenshot desktop\|burst\|window\|window-burst ...` | 否 | 同命令系列 |
| 非搶焦點指定視窗截圖 | `kiseki background window screenshot ...` | 是 | 同命令 |
| 指定視窗的訊息／API 輔助輸入 | `kiseki background window text\|key\|mouse\|drag ...` | 是（依目標而定） | `kiseki background window screenshot` |
| Linux 隔離虛擬桌面 | `kiseki background desktop ...` | 是 | `kiseki background desktop screenshot` |
| Cua Driver 目標路由自動化 | `kiseki background cua ...` | 是（依 provider 而定） | `kiseki background cua screenshot` 或 `background cua state --output` |
| 非視覺 UI 結構觀察 | `kiseki observe ui ...` | 純觀察 | 結構化 JSON 輸出 |

---

## 常用命令總覽

```text
# 設定、診斷與權限
kiseki config path|show|validate
kiseki config-ui [--host 127.0.0.1] [--port 8787] [--allow-non-loopback]
kiseki capabilities
kiseki doctor
kiseki modes [--json]
kiseki permissions macos screen-recording|accessibility [--prompt] [--open-settings]

# 目標探索與 UI 觀察
kiseki target list [--target-title <text>|--target-pid <pid>|--target-window-id <id>]
kiseki target inspect [target selector]
kiseki observe ui [target selector] --provider auto|uia|ax|window-tree

# 前景截圖與輸入
kiseki screenshot desktop|window|burst|window-burst ...
kiseki input key|combo|text|mouse|drag|sequence ...

# 背景與隔離桌面操作
kiseki background window screenshot|text|key|mouse|drag [target selector] ...
kiseki background desktop start|launch|screenshot|text|key|mouse|stop ...
kiseki background cua setup|status|update|tools|describe|call|driver ...
kiseki background cua launch|windows|state|screenshot|click|text|key|hotkey|drag|draw ...
kiseki background cua feedback status|enable|motion|style|preset ...

# 巨集、教學錄製與心跳排程
kiseki macro validate|run --file macro.json
kiseki teach record [--output session-dir] [--duration-ms n] [--text "..."]
kiseki teach annotate --session session-dir --frame-index n|--event-index n --text "..."
kiseki teach transcribe --audio-file note.wav --output transcript.json
kiseki daemon run [--once]
```

---

## 巨集、教學錄製與內建 Agent Skills

- **JSON 巨集與精準輸入序列：** `kiseki macro validate|run` 與 `kiseki input sequence --file` 支援 `key`、`combo`、`text`、`mouse`、`drag`、`background-mouse`、`background-drag`、`screenshot`、`background-screenshot`、`sleep`，並在結束、失敗或取消時自動釋放按住的按鍵與滑鼠按鍵。細節見 [docs/native-input.md](docs/native-input.md)。
- **Agivar 風格教學包：** `kiseki teach record` 產生 `manifest.json`、`actions.json`、`frames.json`、`timeline.json`、`events.jsonl`、`keyframes/` 與 `SKILL.md`，亦可選配 `tools/teach_transcribe.py`（支援 `--revision` 與 `--no-download`）進行本機語音轉錄。
- **兩個內建 Agent Skills（位於 `skills/`，安裝後位於 `share/kiseki/skills`）：**
  - [kiseki-project](skills/kiseki-project/SKILL.md)：執行檔探索、模式選擇、精準操作、UI 觀察與跨平台開發驗證。
  - [kiseki-teach-recording](skills/kiseki-teach-recording/SKILL.md)：教學錄製、安全狀態／停止控制、教學包嚴格驗證與 Skill 草案編譯。

```bash
python3 skills/kiseki-project/scripts/inspect_runtime.py --probe
python3 -m unittest discover -s test/skills -v
```

---

## 可選 Cua Driver 整合（`trycua/cua`）

當你需要跨 macOS、Linux、Windows 的目標路由背景操作時，可透過 `kiseki background cua` 銜接上游 [trycua/cua](https://github.com/trycua/cua)（`cua-driver`）：

```bash
kiseki background cua setup
kiseki background cua status
kiseki background cua windows
kiseki background cua catalog
kiseki background cua describe get_window_state --json
kiseki background cua call get_window_state --file request.json
```

Kiseki 依 **Cua Driver 0.76.4** 的原始碼介面整合。`catalog` 列出已安裝版本的命令、工具、參數格式和對應指令。`tool 名稱 --file -` 從標準輸入讀取 JSON，`mcp` 支援雙向串流。實際可用功能取決於平台、授權及擴充套件。詳見 [操作及更新說明](docs/cua.md)。

`kiseki cua providers` 可在不啟動程式的情況下檢查本機有哪些上游工具。`kiseki cua catalog` 讀取通用 Cua CLI 的命令和 MCP 目錄。用 `kiseki cua sandbox -- --help` 或 `kiseki cua spaces -- --help` 查看沙箱與 Spaces 指令。Lume、Bench、Cuabot、Cua-S1 等需另外安裝與設定。

---

## 從原始碼建置

需要支援 C++20 的編譯器與 CMake 3.24+（所有相依函式庫皆以 SHA-256 鎖定版本下載）：

```bash
cmake -S . -B build -DKISEKI_BUILD_TESTING=ON
cmake --build build
ctest --test-dir build --output-on-failure
```

- Linux 需安裝 `libx11-dev libxtst-dev libglib2.0-dev libgdk-pixbuf-2.0-dev` 以啟用完整 X11 與 Wayland Portal 截圖。
- Windows 若要同時建置並打包 `IbInputSimulator.dll`，請加上 `-DKISEKI_IBINPUTSIMULATOR_SOURCE=<路徑>` 與 `-DKISEKI_VCPKG_ROOT=<路徑>`。

---

## 授權條款

Kiseki Input 自身的原始碼以 [MIT 授權條款](LICENSE) 釋出。MIT 授權條款僅涵蓋 Kiseki Input 本身，不含第三方相依元件（列於 [cmake/PackageNotices.txt](cmake/PackageNotices.txt)，安裝於 `share/kiseki/licenses`）及獨立安裝的 Cua Driver（見 [cua.ai](https://cua.ai)）。

## 致謝

- 特別感謝 [Chaoses-Ib/IbInputSimulator](https://github.com/Chaoses-Ib/IbInputSimulator)，Kiseki Input 的 Windows 可選驅動級輸入後端以該專案的 `IbInputSimulator.dll` 為核心設計。
- 感謝 [trycua/cua](https://github.com/trycua/cua) 提供 `cua-driver`，作為 Kiseki 可選的跨平台背景 computer-use 後端。
- 感謝 Codex 與 GPT-5.5 協助實作、Windows 實機測試、巨集驗證與展示素材製作。
