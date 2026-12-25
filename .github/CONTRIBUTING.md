## How do I report a problem?

Fill in [the form](https://github.com/tmux/tmux-windows/issues/new/choose).
It asks what went wrong, which build you have, your Windows version, and your
terminal and shell. The rest of this page is for when you can add more.

If you can't tell whether the problem is in the Windows build or in tmux
itself, report it here.

Issues are public. Please [report a security problem
privately](https://github.com/tmux/tmux-windows/security/advisories/new)
instead.

## Which build do I have?

The installer shows the name when it finishes, for example
`preview-20261224-151e093d (x64)`. The ZIP files on
[Releases](https://github.com/tmux/tmux-windows/releases) have it in their
names too.

If you have neither, open the file `VERSIONS` and copy its first line. It is
in the ZIP file, and the installer puts it beside `tmux.exe` in
`%LOCALAPPDATA%\Programs\tmux`.

`tmux -V` is not enough, because it prints the same for different previews.

The problem may be fixed already. To find out, [update
tmux](README.md#quick-install), run `tmux kill-server`, which ends all your
sessions, and try again.

## How do I test without my .tmux.conf?

Open a new terminal window and start a separate tmux server that loads no
configuration file. `/dev/null` works on Windows too.

    tmux -L test kill-server
    tmux -L test -f /dev/null new

The first command ends an earlier test server. If there is none, it says so
and you can go on. Your other sessions are not affected.

## How do I get logs from tmux?

Add `-vv` when you start the test server. tmux then writes log files to the
current folder.

    tmux -L test kill-server
    tmux -L test -vv -f /dev/null new

Leave out `-f /dev/null` if the problem only happens with your configuration.

Make the problem happen, then run `tmux -L test kill-server` again and attach
these files to your issue. They grow quickly, so put them in a ZIP file.

- `tmux-client-*.log`
- `tmux-server-*.log`
- `tmux-out-*.log`

The logs contain what is typed and shown in the test session, and issues are
public. Keep passwords and anything private out of it.
