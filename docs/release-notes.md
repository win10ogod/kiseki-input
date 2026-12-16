Download the installer matching your operating system and CPU from **Assets**:

- **Windows x64:** `.exe` installer; `.zip` for a portable installation.
- **macOS 14+:** `Darwin-arm64.pkg` for Apple Silicon or `Darwin-x86_64.pkg` for Intel. Archives are also available.
- **Linux:** `.deb` for Ubuntu 22.04+ / compatible Debian systems; `.tar.gz` for a custom prefix. Choose `x86_64` or `aarch64`.

Every package has a matching `.sha256` file. Windows packages include the optional `IbInputSimulator.dll` (loaded strictly from the executable directory); device-specific driver prerequisites remain separate.

After installation, open a new terminal and run `kiseki --version`. To begin CUA operation, run `kiseki background cua setup`: it installs a missing official Cua Driver over HTTPS (TLS 1.2+) and checks for updates at workflow startup at most once per 24 hours (`kiseki background cua update` checks now; disable anytime with `--no-update` or `KISEKI_CUA_AUTO_UPDATE=0`). Kiseki-started installs and updates do not connect other agents to the Driver, run its desktop self-test, edit shell PATH on update, or register the Windows elevated logon task. macOS requires the normal Accessibility and Screen Recording grants.

The embedded configuration WebUI (`kiseki config-ui`) binds to loopback only by default (`--allow-non-loopback` is required for non-loopback interfaces) and enforces CSRF tokens plus `Host`/`Origin` validation. See [SECURITY.md](https://github.com/win10ogod/kiseki-input/blob/master/SECURITY.md) for the security architecture and checksum verification steps.

The `background cua` CLI was checked with Cua Driver 0.73.7, the current stable release, on Windows, macOS and Linux. It can query the installed CLI (`catalog`) and tool schemas (`tools --json`, `describe NAME --json`), read tool JSON from stdin (`--file -`) and opt in to direct streams (`driver --stdio -- ...`). When `draw` fails it reports how many segments were sent, and a batch that the Driver refused as a whole counts as none.

`teach record` needs an output directory without an earlier recording, `teach annotate` rejects frame and event indexes that are not in the recording, and `background desktop` commands accept the `--state-dir` given to `start`. See the [CUA guide](https://github.com/win10ogod/kiseki-input/blob/master/docs/cua.md).

Read the [installation guide](https://github.com/win10ogod/kiseki-input/blob/master/docs/install.md) or open `share/kiseki/install.html` in your installation for step-by-step instructions, agent skill locations, and troubleshooting.
