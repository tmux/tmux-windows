# tmux-keep: servers that stay after signing out (see win32\keep\README.md).
#
# Installing its service changes the machine, so most of this runs only with
# TMUX_KEEP_TEST=1, as an administrator, on a machine somebody is signed in at,
# and it leaves the machine without the service. With TMUX_KEEP_TEST=signout it
# also signs that user out, and checks what is left: only for a machine that is
# there for tests.
$tmux = if ($env:TMUX_EXE) { $env:TMUX_EXE } else { (Resolve-Path (Join-Path $PSScriptRoot "..\tmux\tmux.exe")).Path }
$keep = Join-Path (Split-Path $tmux) "tmux-keep.exe"
$script:failed = 0
function Check { param([bool]$ok, [string]$what)
    if ($ok) { Write-Host "PASS $what" } else { Write-Host "FAIL $what"; $script:failed++ } }

# Run a program here and return what it printed; its exit code is in $code.
function Run { param([string]$exe, [string]$line)
    $out = [IO.Path]::GetTempFileName(); $err = [IO.Path]::GetTempFileName()
    $p = Start-Process -FilePath $exe -ArgumentList $line -NoNewWindow -PassThru `
        -RedirectStandardOutput $out -RedirectStandardError $err
    $null = $p.Handle
    if (-not $p.WaitForExit(60000)) { $p.Kill(); Write-Host "FAIL $line timed out"; $script:failed++ }
    $script:code = $p.ExitCode
    $text = [string](Get-Content $out -Raw) + [string](Get-Content $err -Raw)
    Remove-Item $out, $err
    Write-Host ">>> $line`n$($text.TrimEnd())`n<<< exit $script:code"
    return $text
}

$null = Run $keep " "
Check ($code -eq 1) "without a command it says how it is used"
$null = Run $keep "start new-session"
Check ($code -eq 1) "start takes nothing but -f, -L and -S"

$admin = ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole(
    [Security.Principal.WindowsBuiltInRole]::Administrator)
$user = (Get-CimInstance Win32_ComputerSystem).UserName
if ($env:TMUX_KEEP_TEST -and $admin) {
    # Everybody can read this and only administrators can write to it, as in a
    # real installation, except for "work", which is for the user.
    $dir = Join-Path $env:SystemDrive ("tmux-keep-test-" + [IO.Path]::GetRandomFileName())
    New-Item -ItemType Directory $dir, "$dir\work" | Out-Null
    icacls "$dir\work" /grant "*S-1-5-32-545:(OI)(CI)M" | Out-Null
    Copy-Item $tmux, $keep $dir

    # A file that is no DLL stops a program that looks for it there.
    New-Item -ItemType Directory "$dir\dll" | Out-Null
    Copy-Item $keep "$dir\dll"
    Set-Content "$dir\dll\userenv.dll" "no DLL"
    $null = Run "$dir\dll\tmux-keep.exe" " "
    Check ($code -eq 1) "it takes no DLL from its own folder"

    $null = Run $keep "install"
    Check ($code -eq 0) "it installs"
    $null = Run $keep "install"
    Check ($code -eq 0) "it installs again over an older one"

    # Whoever is signed in may start the service, and may do so all the time.
    $starts = Start-Job { while ($true) { sc.exe start tmux-keep } }
    Start-Sleep 3
    $bad = @(1..5 | Where-Object { $null = Run $keep "install -f"; $code -ne 0 }).Count
    Check ($bad -eq 0) "it installs while somebody keeps starting the service"
    $null = Run $keep "remove -f"
    Check ($code -eq 0 -and -not (Get-Service tmux-keep -ErrorAction SilentlyContinue)) "and is removed"
    Remove-Job $starts -Force
    $null = Run $keep "install"
    Check ($code -eq 0) "it installs after that"
    $service = Get-CimInstance Win32_Service -Filter "Name='tmux-keep'"
    Check ($service.PathName -eq "`"$env:ProgramFiles\tmux-keep\tmux-keep.exe`" service") "the service runs from Program Files"
    Check ($service.StartMode -eq "Manual" -and $service.State -eq "Stopped") "the service does not run by itself"
    $acl = (Get-Acl "$env:ProgramFiles\tmux-keep\tmux-keep.exe").Access | Where-Object {
        $_.IdentityReference -match "Users|Everyone|INTERACTIVE|Authenticated" -and
        $_.FileSystemRights -match "Write|Modify|FullControl|Delete" }
    Check (-not $acl) "only administrators can change its program"
    $null = Run $keep "start -L keeptest"
    Check ($code -eq 1) "an administrator's token is refused"
} else { Write-Host "NOTE without TMUX_KEEP_TEST or an administrator: the service is not tested" }

# Run a script on the signed-in user's desktop with the rights they normally
# have, and return what it wrote. What it checks is a line of PASS or FAIL.
function Desktop { param([string]$name, [string]$script, [int]$seconds = 90, [string]$level = "Limited")
    $file = "$dir\work\$name.ps1"; $out = "$dir\work\$name.txt"
    Set-Content $file ("`$dir = '$dir'; `$out = '$out'`nSet-Location `$dir`n" +
        "function Say { param([string]`$s) while (`$true) { try { Add-Content `$out `$s -ErrorAction Stop; return } catch { Start-Sleep -Milliseconds 50 } } }`n" +
        "function Check { param([bool]`$ok, [string]`$what) if (`$ok) { Say `"PASS `$what`" } else { Say `"FAIL `$what`" } }`n" +
        "try {`n" + $script + "`n} catch { Say `"FAIL `$_`" }`nSay 'finished'")
    $action = New-ScheduledTaskAction -Execute powershell.exe -Argument "-NoProfile -ExecutionPolicy Bypass -WindowStyle Hidden -File `"$file`""
    $set = New-ScheduledTaskSettingsSet -AllowStartIfOnBatteries -DontStopIfGoingOnBatteries
    $who = New-ScheduledTaskPrincipal -UserId $user -LogonType Interactive -RunLevel $level
    Register-ScheduledTask "tmux-keep-test" -Action $action -Settings $set -Principal $who -Force | Out-Null
    Start-ScheduledTask "tmux-keep-test"
    for ($i = 0; $i -lt $seconds * 5; $i++) {
        Start-Sleep -Milliseconds 200
        $text = Get-Content $out -ErrorAction SilentlyContinue
        if ($text -contains "finished") { break }
    }
    Unregister-ScheduledTask "tmux-keep-test" -Confirm:$false
    $script:said = $text
    $text | ForEach-Object { Write-Host "desktop: $_" }
    if ($text -notcontains "finished") { Write-Host "FAIL $name did not finish"; $script:failed++ }
    $script:failed += @($text | Where-Object { $_ -match "^FAIL" }).Count
}

if ($dir -and $user) {
    # Without User Account Control, or as the built-in Administrator, even the
    # desktop has an administrator's rights, and tmux-keep has nothing to offer.
    Desktop "who" 'Say ("elevated " + [bool](whoami /groups | Select-String "S-1-16-12288"))'
    $plain = $script:said -contains "elevated False"
    if (-not $plain) { Write-Host "NOTE the desktop here has an administrator's rights: no server is started" }
}
if ($plain) {
    # A file that the user may not read or run.
    New-Item -ItemType Directory "$dir\locked" | Out-Null
    Copy-Item $tmux "$dir\locked\tmux.exe"
    icacls "$dir\locked" /inheritance:r /grant "*S-1-5-32-544:(OI)(CI)F" "*S-1-5-18:(OI)(CI)F" | Out-Null

    # A program with this label runs with it, as a sandboxed one does.
    New-Item -ItemType Directory "$dir\low" | Out-Null
    Copy-Item $tmux, $keep "$dir\low"
    icacls "$dir\low\*.exe" /setintegritylevel low | Out-Null

    # Links, as winget makes them, and a copy that is not the installed one.
    New-Item -ItemType Directory "$dir\link", "$dir\other" | Out-Null
    foreach ($name in "tmux.exe", "tmux-keep.exe") {
        New-Item -ItemType SymbolicLink "$dir\link\$name" -Target "$dir\$name" | Out-Null }
    Copy-Item $tmux, $keep "$dir\other"
    (Get-Item "$dir\other\tmux-keep.exe").LastWriteTime = Get-Date

    Desktop "start" @'
$t = & .\tmux-keep.exe start -L keeptest -f NUL 2>&1 | Out-String
Say $t
Check ($LASTEXITCODE -eq 0 -and $t -match 'stays when you sign out') 'it starts a server'
$t = & .\tmux-keep.exe start -L keeptest -f NUL 2>&1 | Out-String
Check ($LASTEXITCODE -eq 0 -and $t -match 'already') 'a second time it says that it is there'
$serverPid = & .\tmux.exe -L keeptest display-message -p '#{pid}'
Check ((Get-Process -Id $serverPid).SessionId -eq 0) 'the server is outside the desktop session'

# The rights in a pane are those on the desktop, no more.
$here = whoami /all | Out-String
& .\tmux.exe -L keeptest send-keys "whoami /all > `"$dir\work\who.txt`" & echo x > C:\Windows\tmux-keep-test.txt & echo %TMUX_KEEP_CHECK% > `"$dir\work\env.txt`"" Enter
for ($i = 0; $i -lt 50 -and -not (Test-Path "$dir\work\env.txt"); $i++) { Start-Sleep -Milliseconds 200 }
Start-Sleep -Milliseconds 500
$there = Get-Content "$dir\work\who.txt" | Out-String
if ($here -ne $there) { Say $here; Say $there }
Check ($here -eq $there) 'a pane has the same groups, label and privileges as the desktop'
Check (-not (Test-Path C:\Windows\tmux-keep-test.txt)) 'a pane cannot write to C:\Windows'

$t = & .\low\tmux.exe -L keeptest list-sessions 2>&1 | Out-String
Say $t
Check ($LASTEXITCODE -ne 0) 'a program with a low label cannot reach the server'

# A folder for %TEMP% that goes with the session, as Remote Desktop makes them.
$temp = $env:TEMP; $env:TEMP = "$temp\$((Get-Process -Id $PID).SessionId)"
$t = & .\tmux-keep.exe start -L keeptemp -f NUL 2>&1 | Out-String
Say $t
Check ($LASTEXITCODE -eq 1 -and $t -match 'TMUX_TMPDIR') 'no server whose socket goes at sign-out'
$env:TMUX_TMPDIR = $temp
& .\tmux-keep.exe start -L keeptemp -f NUL 2>&1 | Out-Null
Check ($LASTEXITCODE -eq 0) 'but one with a TMUX_TMPDIR'
& .\tmux.exe -L keeptemp kill-server
$env:TEMP = $temp; $env:TMUX_TMPDIR = $null

$t = & .\link\tmux-keep.exe start -L keeplink -f NUL 2>&1 | Out-String
Say $t
Check ($LASTEXITCODE -eq 0 -and $t -notmatch 'another version') 'through a link it is the same version'
& .\tmux.exe -L keeplink kill-server
$t = & .\other\tmux-keep.exe start -L keepother -f NUL 2>&1 | Out-String
Check ($LASTEXITCODE -eq 0 -and $t -match 'another version') 'it says when the service is of another version'
& .\tmux.exe -L keepother kill-server

# Not a tmux.exe that only lies in the current directory.
$path = $env:PATH; $env:PATH = "$env:windir\System32"
$t = & "$env:ProgramFiles\tmux-keep\tmux-keep.exe" start -L keephere -f NUL 2>&1 | Out-String
Check ($LASTEXITCODE -eq 1 -and $t -match 'no tmux.exe') 'the current directory is not searched'
$env:PATH = $path

# An ordinary server is left alone.
& .\tmux.exe -L keepplain -f NUL new-session -d
$t = & .\tmux-keep.exe start -L keepplain -f NUL 2>&1 | Out-String
Check ($LASTEXITCODE -eq 1 -and $t -match 'cannot be moved') 'a server that is running already is not touched'
& .\tmux.exe -L keepplain kill-server
'@

    # What a program that is not tmux-keep may try.
    $ask = @'
Add-Type -AssemblyName System.Core
function Ask { param([byte[]]$message, [string]$level = 'Impersonation')
    $p = New-Object IO.Pipes.NamedPipeClientStream '.', 'ProtectedPrefix\Administrators\tmux-keep', 'InOut', 'None', $level
    try {
        $p.Connect(15000); $p.ReadMode = 'Message'
        $p.Write($message, 0, $message.Length)
        $b = New-Object byte[] 64; $n = $p.Read($b, 0, 64)
        if ($n -ne 12) { return 'closed' }
        return "$([BitConverter]::ToUInt32($b, 4)) $([BitConverter]::ToUInt32($b, 8))"
    } catch { return 'closed' } finally { $p.Dispose() }
}
function Message { param([string[]]$strings, [uint32[]]$lengths, [uint32]$magic = 0x314b4d54)
    $m = New-Object IO.MemoryStream; $w = New-Object IO.BinaryWriter $m
    if (-not $lengths) { $lengths = $strings | ForEach-Object { $_.Length } }
    $w.Write($magic); foreach ($l in $lengths) { $w.Write($l) }
    foreach ($s in $strings) { $w.Write([Text.Encoding]::Unicode.GetBytes($s)) }
    return , $m.ToArray()
}
$z = [string][char]0
$exe = "$dir\tmux.exe$z"; $line = "tmux -L keephostile -f NUL new-session -d$z"; $cwd = "$dir$z"; $env0 = "A=b$z$z"
$l = [uint32[]]($exe.Length, $line.Length, $cwd.Length, $env0.Length)
'@
    Desktop "hostile" ($ask + "`n" + @'
# 1 is KEEP_BAD_REQUEST in tmux-keep.c, 6 is KEEP_NOT_STARTED.
Check ((Ask (New-Object byte[] 1)) -eq '1 0') 'one byte'
Check ((Ask (Message $exe, $line, $cwd, $env0 $l 1)) -eq '1 0') 'another magic number'
Check ((Ask (Message $exe, $line, $cwd, $env0 ($l[0], $l[1], $l[2], ($l[3] + 1)))) -eq '1 0') 'a length beyond the end'
Check ((Ask (Message $exe, $line, $cwd, $env0 ($l[0], $l[1], $l[2], ($l[3] - 1)))) -eq '1 0') 'a length short of the end'
foreach ($big in 0, 1, 2147483647, 2147483648, 4294967295) {
    for ($i = 0; $i -lt 4; $i++) {
        $x = [uint32[]]$l.Clone(); $x[$i] = [uint32]$big
        $r = Ask (Message $exe, $line, $cwd, $env0 $x)
        if ($r -ne '1 0') { Check $false "string $i with the length $big ($r)" }
    }
}
Check ((Ask (Message "$dir\tm$($z)x.exe$z", $line, $cwd, $env0)) -eq '1 0') 'a null inside a path'
Check ((Ask (Message $exe, $line, $cwd, "A=b$($z)x")) -eq '1 0') 'an environment without an end'
foreach ($path in "\\127.0.0.1\c$\Windows\System32\cmd.exe$z", "\\.\pipe\x$z", "tmux.exe$z", "C:tmux.exe$z") {
    Check ((Ask (Message $path, $line, $cwd, $env0)) -eq '1 0') "the program $($path.TrimEnd([char]0))"
    Check ((Ask (Message $exe, $line, $path, $env0)) -eq '1 0') "the directory $($path.TrimEnd([char]0))"
}
Check ((Ask (New-Object byte[] 600000)) -eq 'closed') 'a message that is too long'
Check ((Ask (Message "$dir\locked\tmux.exe$z", $line, $cwd, $env0)) -eq '6 5') 'a program that the user may not read'
Check ((Ask (Message $exe, $line, $cwd, $env0) 'Identification') -match '^6 ') 'a token that may only be looked at'
$r = Ask (Message $exe, $line, $cwd, $env0) 'Anonymous'
Check ($r -eq 'closed') "no token ($r)"
& .\tmux.exe -L keephostile list-sessions 2>$null | Out-Null
Check ($LASTEXITCODE -ne 0) 'none of these started anything'

# One that connects and says nothing keeps nobody else out for long.
$quiet = New-Object IO.Pipes.NamedPipeClientStream '.', 'ProtectedPrefix\Administrators\tmux-keep', 'InOut', 'None', 'Impersonation'
$quiet.Connect(15000)
$t = & .\tmux-keep.exe start -L keepquiet -f NUL 2>&1 | Out-String
Check ($LASTEXITCODE -eq 0) 'a silent caller does not keep others out'
$quiet.Dispose()
& .\tmux.exe -L keepquiet kill-server

# A low label, as a sandboxed program has.
$t = & low\tmux-keep.exe start -L keeplow -f NUL 2>&1 | Out-String
Say $t
Check ($LASTEXITCODE -eq 1 -and $t -match 'sandboxed') 'a program with a low label'

# Nobody else can make the pipe while the service does not run.
& .\tmux.exe -L keeptest kill-server
for ($i = 0; $i -lt 200 -and (Get-Service tmux-keep).Status -ne 'Stopped'; $i++) { Start-Sleep -Milliseconds 200 }
Check ((Get-Service tmux-keep).Status -eq 'Stopped') 'without servers the service stops'
$made = $true
try { (New-Object IO.Pipes.NamedPipeServerStream 'ProtectedPrefix\Administrators\tmux-keep', 'InOut', 1, 'Message').Dispose() } catch { $made = $false; Say "$_" }
Check (-not $made) "the user cannot make a pipe of the service's name"
'@) 180

    Desktop "crash" @'
& .\tmux-keep.exe start -L keeptest -f NUL 2>&1 | Out-Null
Check ($LASTEXITCODE -eq 0) 'a server before the service is killed'
'@
    Stop-Process -Force -Id (Get-CimInstance Win32_Service -Filter "Name='tmux-keep'").ProcessId
    Start-Sleep 2
    Check (-not (Get-Process tmux -ErrorAction SilentlyContinue | Where-Object { $_.Path -like "$dir\*" })) "no server is left without the service"

    # The service's own answer to those that tmux-keep.exe would not send on:
    # 2 is KEEP_ELEVATED, and with a low label there is no way to the pipe.
    Copy-Item "$env:windir\System32\WindowsPowerShell\v1.0\powershell.exe" "$dir\low" -ErrorAction SilentlyContinue
    icacls "$dir\low\powershell.exe" /setintegritylevel low 2>$null | Out-Null
    Set-Content "$dir\low\ask.ps1" ("`$dir = '$dir'`n" + $ask + "`nAsk (Message `$exe, `$line, `$cwd, `$env0)`n[Security.Principal.WindowsIdentity]::GetCurrent().Groups.Value -match '^S-1-16-'")
    Desktop "levels" @'
& .\tmux-keep.exe start -L keeptest -f NUL 2>&1 | Out-Null
$t = & low\powershell.exe -NoProfile -ExecutionPolicy Bypass -File low\ask.ps1 2>&1 | Out-String
Say $t
Check ($t -match 'closed') 'the pipe is closed to a program with a low label'
& .\tmux.exe -L keeptest kill-server
'@
    Desktop "elevated" ($ask + "`n" + @'
if (-not (whoami /groups | Select-String 'S-1-16-12288')) { Say 'NOTE this user is no administrator' } else {
    Start-Service tmux-keep
    Check ((Ask (Message $exe, $line, $cwd, $env0)) -eq '2 0') "the service refuses an administrator's token"
}
'@) 60 "Highest"

    if ($env:TMUX_KEEP_TEST -eq "signout") {
        Desktop "before" @'
& .\tmux.exe -L keepplain -f NUL new-session -d
$t = & .\tmux-keep.exe start -L keeptest -f NUL 2>&1 | Out-String
Check ($LASTEXITCODE -eq 0) 'a server that stays'
& .\tmux.exe -L keeptest send-keys "ping -t 127.0.0.1" Enter
Set-Content "$dir\work\reg.ps1" 'while (1) { $o = "$PSScriptRoot\reg.txt"; try { Set-ItemProperty HKCU:\Environment TMUX_KEEP_CHECK (Get-Date -Format o) -EA Stop; Set-Content $o ok } catch { Set-Content $o $_ }; Start-Sleep 1 }'
& .\tmux.exe -L keeptest new-window -d "powershell -NoProfile -ExecutionPolicy Bypass -File $dir\work\reg.ps1"
for ($i = 0; $i -lt 100 -and -not (Test-Path "$dir\work\reg.txt"); $i++) { Start-Sleep -Milliseconds 200 }
Check ((Get-Content "$dir\work\reg.txt") -eq 'ok') 'a program in it can write to the user registry'
'@
        $session = (Get-Process explorer | Select-Object -First 1).SessionId
        $mine = Get-CimInstance Win32_Process -Filter "Name='tmux.exe' OR Name='PING.EXE'" | Where-Object SessionId -eq 0
        logoff $session
        for ($i = 0; $i -lt 100 -and (Get-Process -EA SilentlyContinue | Where-Object SessionId -eq $session | Where-Object Name -eq explorer); $i++) { Start-Sleep -Milliseconds 500 }
        Start-Sleep 5
        Check (-not (Get-CimInstance Win32_Process -Filter "Name='tmux.exe'" | Where-Object CommandLine -match "keepplain")) "signed out: the ordinary server has ended"
        $gone = @($mine | Where-Object { -not (Get-Process -Id $_.ProcessId -ErrorAction SilentlyContinue) })
        Check ($mine -and -not $gone) "signed out: the server that stays and the program in it are running"
        Remove-Item "$dir\work\reg.txt" -ErrorAction SilentlyContinue; Start-Sleep 4
        Check ((Get-Content "$dir\work\reg.txt" -ErrorAction SilentlyContinue) -eq "ok") "signed out: a program in it still has the user's registry"
    }
}

if ($dir) {
    Get-Process tmux -ErrorAction SilentlyContinue | Where-Object { $_.Path -like "$dir\*" } | Select-Object Id, SessionId | Out-String | Write-Host
    $running = (Get-Service tmux-keep).Status -eq "Running"
    $null = Run $keep "remove"
    if ($running) {
        Check ($code -ne 0 -and (Get-Service tmux-keep).Status -eq "Running") "it is not removed under a running server"
        $null = Run $keep "remove -f"
    }
    Check ($code -eq 0) "it is removed"
    Check (-not (Get-Service tmux-keep -ErrorAction SilentlyContinue)) "the service is gone"
    Check (-not (Test-Path "$env:ProgramFiles\tmux-keep")) "its folder is gone"
    Check (-not (Get-Process tmux -ErrorAction SilentlyContinue | Where-Object { $_.Path -like "$dir\*" })) "and no server of it is left"
    Remove-Item $dir -Recurse -Force -ErrorAction SilentlyContinue
}
Write-Host "checks that failed: $script:failed"
