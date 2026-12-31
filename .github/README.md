# tmux for Windows

[tmux](https://github.com/tmux/tmux) is a terminal multiplexer. The native
Windows build runs as a single executable, `tmux.exe`, without Cygwin, MSYS2
or WSL. Panes can run `cmd.exe`, PowerShell, Git Bash or any other console
program. Sessions keep running when you detach or your SSH connection drops.
A new option in the preview builds also keeps them when you [sign out of
Windows](#keep-sessions-when-you-sign-out).

The Windows build follows tmux's `master` branch. A compatibility layer in
[`win32/compat`](../win32/compat) provides the POSIX calls tmux needs, and
`win32/regress` contains its tests. The four places that start a process call
the compatibility layer instead of `fork()`. The layer also defines what
counts as an absolute path through `tmux.h`.

![tmux on Windows: cmd.exe, PowerShell and bash in one window](../win32/tmux-on-windows.gif)

## Install

### Quick install

Run this command in PowerShell.

    irm https://raw.githubusercontent.com/tmux/tmux-windows/main/win32/install.ps1 | iex

This installs the latest regular release, or the latest preview if no
regular release is available. Run the same command again to update.

### Install with Scoop

If you use [Scoop](https://scoop.sh), you can install a preview build from its
`versions` bucket. Adding a bucket requires Git.

    scoop bucket add versions
    scoop install versions/tmux-preview

To update, run `scoop update tmux-preview`. Scoop will not update or uninstall
tmux while its server is running, so run `tmux kill-server` first.

### Two-step install

Download the installer first if you want to read the script or pass options
such as `-Preview` or `-Version`.

#### Step 1. Download the installer

In PowerShell, save [`install.ps1`](../win32/install.ps1) to the current folder.

    irm https://raw.githubusercontent.com/tmux/tmux-windows/main/win32/install.ps1 -OutFile install.ps1

#### Step 2. Run the installer

In the same PowerShell window, run **one** of the commands below.

**Latest regular release.** This is the default. If no regular release is
available, the installer uses the latest preview.

    powershell -ExecutionPolicy Bypass -File install.ps1

**Newest build, including previews.** Add `-Preview` to get whichever build
was published most recently.

    powershell -ExecutionPolicy Bypass -File install.ps1 -Preview

**Specific build.** Copy a tag from
[Releases](https://github.com/tmux/tmux-windows/releases) and replace
`REPLACE-WITH-TAG` below. Tags starting with `preview-` select previews.

    powershell -ExecutionPolicy Bypass -File install.ps1 -Version 'REPLACE-WITH-TAG'

The installer downloads the build for your machine (x64 or Arm64), verifies
its SHA-256 checksum, installs `tmux.exe` in `%LOCALAPPDATA%\Programs\tmux`
and adds that folder to your `PATH`. It requires no administrator rights.
Run `tmux` in a new Command Prompt, PowerShell or Windows Terminal window,
or over SSH to a Windows machine.

To update tmux, rerun the saved installer. If using `-Version`, specify the
tag for the build to install. Download the script again to get the latest
version of the installer itself. A running tmux server continues to use the
build it started with until you stop it with `tmux kill-server`.

The script also accepts `-Dir` to choose an installation folder, `-NoPath` to
skip the `PATH` update and `-Uninstall` to remove tmux.

To install manually, download the ZIP file for your machine from Releases,
extract it and put `tmux.exe` in a folder on your `PATH`. The executable is
self-contained. To update, run `tmux kill-server` and replace `tmux.exe`.

tmux requires Windows 10 version 1903 or later. Every change is tested on
Windows Server 2022 and 2025 (x64) and Windows 11 (Arm64).

- The configuration file is `%USERPROFILE%\.tmux.conf` (or
  `%USERPROFILE%\.config\tmux\tmux.conf`). A configuration for all users can
  go in an `etc` folder beside `tmux.exe`.
- New panes run `cmd.exe` by default. To open Windows PowerShell in a new
  window from a shell inside tmux, run `tmux new-window powershell`.
  To make PowerShell 7 the default shell, use
  `set -g default-shell "C:/Program Files/PowerShell/7/pwsh.exe"` in your
  `.tmux.conf` configuration file. Windows paths work wherever tmux takes a
  path.
- Each user's tmux server listens on a socket in `%TEMP%`. Only that Windows
  user can connect to it.

## Keep sessions when you sign out

Windows ends every program you started on the desktop when you sign out, tmux
included. Locking the screen or switching users does not end it, and neither
does signing out if you started tmux over SSH.

**New, for trying out:** `tmux-keep` keeps a tmux you start on the desktop. So
far it is only in preview builds newer than 28 December 2026, not in a regular
release. Please [report](https://github.com/tmux/tmux-windows/issues) what
breaks. To install the newest preview, run this command in PowerShell.

    $env:TMUX_INSTALL_PREVIEW = 1; irm https://raw.githubusercontent.com/tmux/tmux-windows/main/win32/install.ps1 | iex

Then turn on `tmux-keep` once. It is off until you do, and Windows asks for an
administrator.

    tmux-keep install

From then on, start tmux with `tmux-keep` and use it as usual.

    tmux-keep start
    tmux attach

After signing out and in again, `tmux attach` finds your sessions with their
programs still running. A restart still ends them.

`tmux-keep install` adds a small Windows service, which starts tmux outside
your desktop session with the rights your desktop has. Because of that,
programs with a window and administrator prompts do not work in these
sessions. Your sign-in stays open while such a tmux runs, also on a shared
computer. [`win32/keep/README.md`](../win32/keep/README.md) explains the
differences, what an administrator should know before turning it on for a
shared computer, and how to remove it.

## Compared with other ways to run tmux on Windows

- **WSL** runs the Linux version of tmux inside a Linux distribution. New
  panes open with the configured Linux shell by default. Windows executables
  can be launched through WSL interoperability.
- **Cygwin and MSYS2** package tmux for their Unix-like environments. Panes
  typically start a shell from that environment, such as Bash. They can
  also launch Windows programs such as Command Prompt and PowerShell.
  The packages require their respective runtimes and use Unix-style paths.
  On Arm64 Windows they run under x64 emulation.
  In a test on the same machine, opening a new tmux window took about
  40 ms with the native build and 80 to 95 ms with those packages.

## Differences from tmux on Unix

- Images (sixel and the kitty protocol) are not built in.
- tmux's terminal descriptions are built in, since Windows has no terminfo
  database.
- The Windows console host sits between tmux and the program in each pane.
  It maintains its own screen and handles operations such as reflowing text
  when a pane is resized.

Maintained by [Aditya Merchant](https://github.com/adios-404). Report problems
with the Windows build in this repository's
[issue tracker](https://github.com/tmux/tmux-windows/issues).

## Building

`tmux.exe` builds with Clang for mingw-w64 and uses the Universal C Runtime
(UCRT) included with Windows 10 and later. The build requires no Visual Studio
installation.

On Linux or macOS, with [llvm-mingw](https://github.com/mstorsjo/llvm-mingw)
(a UCRT build) on your `PATH`:

    win32/build.sh x86_64      # or aarch64

The script fetches libevent and several MSYS2 library packages and verifies
their SHA-256 checksums. For an x86-64 build, it writes `tmux.exe`, the tests
and the licences to `build-x86_64`.

On Windows, clone the source with `git -c core.autocrlf=false clone`, then
run these commands in an MSYS2 CLANG64 or CLANGARM64 shell.

    pacman -S $MINGW_PACKAGE_PREFIX-{clang,libevent,libsystre,libutf8proc,pkgconf} autoconf automake make bison
    sh autogen.sh && ./configure --enable-utf8proc --enable-static && make

## How the release ZIP files are built

GitHub Actions builds each release using `release.yml`. The release notes
identify the source commit and link to the full build log. The workflow runs
`win32/build.sh` with llvm-mingw, the libevent release tarball and several
MSYS2 library packages. The build checks each against a SHA-256 checksum
recorded in `windows.yml` or `win32/build.sh`. The `VERSIONS` file in each
ZIP file lists the tmux commit, compiler version and SHA-256 checksum of each
library. The workflow tests the same binaries on Windows before publishing them.

GitHub also provides a signed attestation for each ZIP file, `tmux.exe` and
`tmux-keep.exe`. To verify a download, use the [GitHub CLI](https://cli.github.com).

    gh attestation verify tmux.exe -R tmux/tmux-windows

## Signing

The release ZIP files are currently unsigned. Windows may warn that the
publisher is unknown when you download a ZIP file with a browser. If you
trust the download, unblock the ZIP file before extracting it. Select
**Unblock** in the file's properties or run `Unblock-File` on it in
PowerShell. Downloads made by the install script do not carry this mark.

## Tests

The following command runs the compatibility layer tests and the end-to-end
test scripts in [`win32/regress/scripts`](../win32/regress/scripts). GitHub
Actions runs these tests for every change through `windows.yml`.

    powershell -ExecutionPolicy Bypass -File win32\regress\run.ps1 build-x86_64

The upstream `regress` suite also runs under Git's `sh`. Of its 385 tests,
199 pass. Most of the other tests either compare pane contents cell by cell
and are affected by the Windows console host, or require Unix tools.

## How it follows tmux

The `main` branch combines tmux's `master` branch with the Windows
compatibility layer. Each week, `sync.yml` merges changes from `master`,
builds the result and runs the tests before updating `main`. If the merge
conflicts or a check fails, the workflow opens an issue. The `release.yml`
workflow publishes weekly preview builds of `main`. Windows releases
follow upstream tmux releases and are built from a branch for each, such as
`release_3.9`.

## Security

To report a security problem privately, select **Report a vulnerability** on
this repository's **Security** tab.

## Licence

The Windows build uses the ISC licence, just like upstream tmux. Each ZIP
file includes the licences for libevent, utf8proc, TRE, libsystre, libintl
and libiconv. The last two use the LGPL, and their source is available through
[MSYS2's packages](https://github.com/msys2/MINGW-packages).
