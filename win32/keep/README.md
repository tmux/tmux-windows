# tmux-keep

Windows ends every program of your desktop session when you sign out.
`tmux-keep` starts a tmux server outside that session, so it is still there
when you sign in again. It is optional and off until somebody installs it.

It is new and for trying out: so far only the preview builds have it. Please
[report](https://github.com/tmux/tmux-windows/issues) what breaks.

## Use

    tmux-keep install

adds the service. Windows asks for an administrator. Once per computer is
enough, and every user of the computer can then use it. On a shared computer,
first unpack tmux to a folder only administrators can write to and install from
there: a program in a user's own folder can be exchanged by that user.

    tmux-keep start

starts a tmux server that stays, with one detached session. Run it from a
normal window, not an administrator's. After that `tmux attach`, `tmux new` and
everything else work as usual. `start` takes tmux's `-f`, `-L` and `-S`, for
example `tmux-keep start -L work`.

After signing in over Remote Desktop, `%TEMP%` can be a folder of that session
alone, which Windows deletes at sign-out together with tmux's socket.
`tmux-keep start` then stops and says how to set `TMUX_TMPDIR`.
Programs in the kept sessions still have the deleted folder as `%TEMP%`. Set
`TEMP` and `TMP` there to another one if they need it.

It does not work where every window is an administrator's: for the built-in
Administrator account, or with User Account Control switched off.

A tmux server that is running already cannot be moved. End it with `tmux
kill-server` first.

    tmux-keep remove

removes the service. If servers it started are still running, it says so and
changes nothing. `tmux-keep remove -f` ends them.

After updating tmux, run `tmux-keep install` again. The service runs its own
copy of `tmux-keep.exe`, which package managers neither update nor remove.
`tmux-keep start` says when that copy is another version.

## What is different in these sessions

- Programs that open a window start, but you cannot see the window.
- Administrator prompts do not appear, so `sudo` and installers that need one
  fail.
- `clip` and other programs that use the clipboard do not reach yours. tmux's
  own copy and paste work, because your terminal does them.
- While you are signed out, Windows may keep encrypted files and saved
  passwords locked. A program that needs them then fails until you sign in.
- A restart, a shutdown or an update that restarts Windows ends the sessions.
- Programs go on using memory and battery. `tmux ls` shows what is there.

## For administrators

- The service is named `tmux-keep` and runs as `LocalSystem` from
  `%ProgramFiles%\tmux-keep`. It starts when somebody runs `tmux-keep start`
  and stops when the last server it started has ended. Stopping it ends those
  servers and the programs in them. A program can leave its reach, for example
  by asking WMI to start another one. Such a program runs until it ends by
  itself or Windows restarts, and signing the user out does not end it.
- It starts any program its caller could start, not only tmux.
- It answers one caller at a time, so a user who keeps connecting can stop
  others from starting a server. Servers that run are not affected.
- It starts tmux with the access token of the user who asks. For a member of
  Administrators that is the limited token their desktop runs with. It stores
  no password. It refuses callers that are elevated, signed in over the network
  or sandboxed with a low label, an AppContainer or a restricted token. Limits
  that a job object sets for a program do not apply to what the service starts.
- It lets anyone signed in at the computer leave programs running after they
  sign out. If signing out has to end everything, do not install it.
- The user's sign-in stays open for as long as a server runs, including the
  credentials Windows holds for it. Changing the password, disabling the
  account or taking it out of a group does not change programs that already
  run. The user's profile stays loaded as well, which may keep a roaming
  profile from being saved.
- These programs run in session 0, beside the services. There a user can
  create names in Windows' global namespace, which takes a privilege on the
  desktop. A program could take a name that another user's program or a service
  looks for.

## How it works

The comment at the top of [`tmux-keep.c`](tmux-keep.c) describes the design.
[`keep.ps1`](../regress/scripts/keep.ps1) tests it. Most of the test installs
the service, so it runs only with `TMUX_KEEP_TEST=1` and as an administrator.
