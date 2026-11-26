TR: Sağdaki releases kısmından indreceksiniz. 

# SchwaPriv
SchwaPriv is a private external overlay for ROB RUN on Windows. It is
distributed as two signed-in-place executables:
File	Role
`SchwaDriver.exe`	Maps and prepares the kernel transport (`WmPort`). Run this once per Windows session.
`SchwaPriv.exe`	Starts the overlay once the game is running.
Both programs require administrator rights, a licence key, and a Windows
session where the mapped driver can load. The two EXEs are the complete
product; the `.bat` files in this repository are build and recovery helpers.
> \*\*Keep the session bootable:\*\* use \*\*Restart\*\*, never \*\*Shut down\*\*, while a
> mapped driver is loaded, or turn Fast Startup off once with `powercfg /h off`.
> Read \[DRIVER\_BOOT\_SAFETY.md](DRIVER\_BOOT\_SAFETY.md) before the first run.
Quick start
Copy `SchwaDriver.exe` and `SchwaPriv.exe` into one folder.
Run `SchwaDriver.exe`, paste your licence key when asked, and wait for
“Driver setup completed”.
Start ROB RUN and wait until the main menu is visible.
Run `SchwaPriv.exe`. The overlay attaches after the configured menu delay.
After a reboot, repeat step 2: a mapped image lives only in RAM.
The launcher stores its extracted payload beside the EXE (`payload\\`) and its
logs in the same folder. The first start also installs the Microsoft Edge
WebView2 Runtime if it is missing.
Requirements
Windows 10 1809+ or Windows 11, 64-bit.
Administrator rights for both EXEs.
Memory Integrity / HVCI and Credential Guard off. VBS and Hyper-V must be
off for the mapper. Secure Boot should stay off while testing.
A valid licence key. Keys are checked offline; revocation is downloaded from
the repository and cached.
Microsoft Edge WebView2 Runtime (installed automatically when needed).
If VBS or Memory Integrity still looks enabled, `SchwaDriver.exe` shows the
detected state and asks whether to continue. The registry value can be stale;
`CONTINUE` tries the mapping anyway. Set `ignore\_vbs=1` in `RobRunAIO.ini` to
skip that question.
Licence keys
Keys are signed tokens, not server lookups:
Format: `SP-XXXX-XXXX-XXXX-XXXX-XXXX-XXXX-XXXX-XXXX`.
A key can be time-limited or lifetime.
An expired key stops working without a network connection.
A revoked key is refused after the client downloads `revoked.txt`; the list
is cached in `%LOCALAPPDATA%\\SchwaPriv\\revoked.txt`.
The active key is saved in `%LOCALAPPDATA%\\SchwaPriv\\license.key`.
A machine that never reaches the network keeps its last cached revocation list.
Connect once after a key is revoked so the client can pick up the update.
Keys, renewals and revocations: Discord @duygularsahte.
Owner tools (not distributed)
The licence generator is intentionally kept out of the release pair:
Path	Purpose
`KEY-GENERATOR.bat`	Opens the key manager UI.
`tools/keygen.ps1`	WPF generator/revoker and `revoked.txt` writer.
`tools/keys.json`	Local record of issued keys: id, dates, note, revoked.
`revoked.txt`	Publish at the repository root on the `main` branch.
The HMAC secret in `tools/keygen.ps1` must match `LICENSE\_SECRET` in
`2\_src\_port/aio\_license.c`. Changing it invalidates every issued key.
Automatic updates
`SchwaPriv.exe` checks the newest GitHub release in the background. When a newer
tag is available it offers to download both EXEs, replaces them after the
process exits and restarts itself. `SchwaDriver.exe` is updated by the same
step.
Configure the repository once in `RobRunAIO.ini`:
```ini
update\_repo=owner/repository
```
The compiled default is `SCHWA\_UPDATE\_REPO` in
`2\_src\_port/schwa\_version.h`. Release tags must be
version numbers such as `v1.1.0`; assets must be named exactly
`SchwaDriver.exe` and `SchwaPriv.exe`.
An offline machine simply skips the check. No account or token is required;
only public releases are read.
Controls
Input	Action
`F1`	Toggle the settings menu
`Insert`	Toggle the overlay
`End`	Quit
Configured aim key	Hold for aim assistance when enabled
Configured auto-steal key (default `E`)	Sent near a character when auto steal is enabled
Settings live in `%LOCALAPPDATA%\\SchwaPrivRobRun\\CoreRR.cfg`. The schema in
`menu\_bridge.h` defines names, defaults and limits.
Fast loot, auto-loot, auto-steal and the runtime FPS booster need the item agent
(`rr\_item\_agent.dll`), which the menu loads on demand. Details:
AIM_LOOT_FPS_UPDATE.md.
Repository layout
Path	Purpose
`1\_run/`	Prebuilt artifacts, dev settings and manual scripts
`2\_src\_port/`	Overlay, reader, renderer, menu, launcher, licence and updater
`3\_src\_driver/`	`WmPort` kernel driver
`4\_src\_mapper/kd2\_src/`	Mapper solution
`5\_src\_loader/`	Small loader used by the older single-EXE flow
`dist/final\_two\_exe/`	Current release pair and end-user notes
`dist/release/`, `dist/two\_exe/`	Older packaging; kept for reference
`docs/`	Screenshots and documentation assets
`offsets/`	Field and rig data
`tools/`	Key generator, offset tools and repository audit
The overlay build still produces `RobRunPort.exe`; some internal identifiers and
log strings keep the historical `RobRunESP` / `RobRunAIO` names. They are not
additional release targets.
Building from source
Read BUILD.md for the full toolchain notes. The short path from the
project root is:
```bat
3\_src\_driver\\build\_driver.bat
2\_src\_port\\build\_port.bat
2\_src\_port\\build\_aio.bat
2\_src\_port\\build\_release\_pair.bat
5\_src\_loader\\build\_loader.bat
```
`build\_release\_pair.bat` is the one that produces the two distributed EXEs in
`dist\\final\_two\_exe`. It compiles `aio\_launcher.c`, `aio\_license.c` and
`aio\_update.c` and links `bcrypt`, `winhttp` and `winmm`.
The self-extracting single-EXE flow is described in
SINGLE_BUILD.md and `5\_src\_loader/README.md`.
Validation
```powershell
python .\\tools\\verify\_repo.py
python -m unittest discover -s .\\tools\\tests -v
```
The audit is static: it checks Markdown links, required inputs, resource ids,
JSON files and Python syntax. It never maps a driver or starts the game. Use
`--strict` to make warnings fail.
Both release EXEs accept `--selftest`, which extracts the payload and reports
the detected security state without mapping anything or asking for a key.
Driver and boot safety
The driver never writes the BCD store and contains no DPC, timer or spinlock
path that could produce `DPC\_WATCHDOG\_VIOLATION`. The known boot failures came
from Fast Startup resuming a hibernated kernel image across a Secure Boot
change, and from mapper cleanup edits. If Windows does not boot:
Boot into Windows Recovery → Startup Repair, or use a restore point.
Run `powercfg /h off` and reboot normally once.
Do not toggle Secure Boot while a mapped image is loaded.
Full analysis and recovery steps: DRIVER_BOOT_SAFETY.md.
Troubleshooting
Symptom	What to check
`SchwaPriv` says the driver is not ready	Run `SchwaDriver.exe` first in the same Windows session
Key rejected	Copy all eight groups; check the expiry date
Key revoked	Contact @duygularsahte on Discord
VBS / Memory Integrity warning	Continue once, or disable Core Isolation and reboot
Mapping fails	VBS/HVCI/Hyper-V off, reboot, run `SchwaDriver.exe` again
Blank settings menu	WebView2 Runtime and `wv2\_error.log`
Update not offered	`update\_repo` in `RobRunAIO.ini`, newest tag, asset names
No world / odd roster	Attachment state, current scene and offset data
Unexpected exit	`crash.log`; a missing log is not proof of a clean exit
Logs in the EXE folder: `aio.log`, `status.log`, `hotkeys.log`, `wv2\_error.log`
and `crash.log`. `robrun\_runtime.txt` caches discovery hints and never makes an
old heap address valid again.
Legal
Original project code is released under the MIT License. Bundled and
derived third-party components keep their own terms; see
THIRD_PARTY_NOTICES.md.
Using an overlay in a live game can violate the game's rules. Privileged memory
operations can destabilise Windows. A successful local write proves only that
operation's observed result; it does not prove server acceptance or system
stability.
Discord: @duygularsahte
