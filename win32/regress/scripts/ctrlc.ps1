# Ctrl+C in a pane stops the program running there, and nothing else.
$tmux = if ($env:TMUX_EXE) { $env:TMUX_EXE } else { (Resolve-Path (Join-Path $PSScriptRoot "..\tmux\tmux.exe")).Path }
$base = if ($env:RUNNER_TEMP) { $env:RUNNER_TEMP } else { $env:TEMP }
$work = Join-Path $base ("work-" + [System.IO.Path]::GetRandomFileName())
New-Item -ItemType Directory -Force $work | Out-Null
Set-Location $work
$env:TMUX_WIN32_LOG = Join-Path $work "layer.log"
$script:failed = 0
# OpenSSH sets SHELL to its own default shell; these scripts type cmd.exe commands.
Remove-Item Env:SHELL -ErrorAction SilentlyContinue
$script:text = ""
$sock = "ctrlc-" + [System.IO.Path]::GetRandomFileName()

function T {
    param([string]$line, [int]$ms = 20000, [string]$expect = $null, [int]$code = 0, [switch]$quiet)
    Write-Host ">>> tmux $line"
    $out = Join-Path $work "out.txt"; $err = Join-Path $work "err.txt"
    $p = Start-Process -FilePath $tmux -ArgumentList "-L $sock $line" -NoNewWindow -PassThru `
        -RedirectStandardOutput $out -RedirectStandardError $err
    $null = $p.Handle
    if (-not $p.WaitForExit($ms)) { $p.Kill(); Write-Host "FAIL timeout after $ms ms"; $script:failed++ }
    $script:text = (Get-Content $out -Raw -Encoding UTF8)
    if ($script:text -and -not $quiet) { Write-Host $script:text.TrimEnd() }
    Get-Content $err | ForEach-Object { Write-Host "stderr: $_" }
    Write-Host "<<< exit $($p.ExitCode)"
    if ($p.ExitCode -ne $code) { Write-Host "FAIL exit code $($p.ExitCode), want $code"; $script:failed++ }
    if ($expect -and -not ($script:text -and $script:text.Contains($expect))) {
        Write-Host "FAIL output does not contain: $expect"; $script:failed++
    } elseif ($expect) { Write-Host "PASS output contains: $expect" }
}
function Check { param([bool]$ok, [string]$what)
    if ($ok) { Write-Host "PASS $what" } else { Write-Host "FAIL $what"; $script:failed++ } }
function Pane { param([string]$target, [string]$text, [int]$seconds = 20)
    for ($i = 0; $i -lt $seconds * 4; $i++) {
        T "capture-pane -p -t $target" -quiet
        if ($script:text -and $script:text.Contains($text)) { Write-Host "PASS pane $target shows: $text"; return }
        Start-Sleep -Milliseconds 250
    }
    Write-Host "FAIL pane $target does not show: $text"; $script:failed++
    Write-Host "----- the pane"; Write-Host $script:text; Write-Host "-----"
}
function Has { param([string]$target, [string]$text, [int]$seconds)
    for ($i = 0; $i -lt $seconds * 4; $i++) {
        T "capture-pane -p -t $target" -quiet
        if ($script:text -and $script:text.Contains($text)) { return $true }
        Start-Sleep -Milliseconds 250
    }
    return $false
}
# Wait until the last line with text in a pane is a prompt (cmd.exe's and
# PowerShell's both end with ">").
function AtPrompt { param([string]$target, [int]$seconds = 10)
    for ($i = 0; $i -lt $seconds * 4; $i++) {
        T "capture-pane -p -t $target" -quiet
        $last = @("$script:text" -split "`n" | ForEach-Object { $_.TrimEnd() } | Where-Object { $_ })[-1]
        if ($last -and $last.EndsWith(">")) { Write-Host "PASS pane $target is back at its prompt"; return }
        Start-Sleep -Milliseconds 250
    }
    Write-Host "FAIL pane $target is not back at its prompt"; $script:failed++
    Write-Host "----- the pane"; Write-Host $script:text; Write-Host "-----"
}
# The ping.exe processes under a pane's first process, however deep.
function Pings { param([string]$target)
    T "display-message -p -t $target `"#{pane_pid}`"" -quiet
    $want = @([int]$script:text.Trim())
    $all = @(Get-CimInstance Win32_Process -Property ProcessId, ParentProcessId, Name)
    $found = @()
    for ($depth = 0; $depth -lt 6 -and $want.Count -gt 0; $depth++) {
        $next = @($all | Where-Object { $want -contains [int]$_.ParentProcessId })
        $found += @($next | Where-Object { $_.Name -eq "PING.EXE" })
        $want = @($next | ForEach-Object { [int]$_.ProcessId })
    }
    return @($found | ForEach-Object { [int]$_.ProcessId })
}
function Gone { param([int[]]$pids, [int]$seconds = 10)
    for ($i = 0; $i -lt $seconds * 4; $i++) {
        if (-not (Get-Process -Id $pids -ErrorAction SilentlyContinue)) { return $true }
        Start-Sleep -Milliseconds 250
    }
    return $false
}
# Type a long ping, see it run ("TTL=" is in every reply, in any language), send
# Ctrl+C, see it stop and the shell go on.
function Stops { param([string]$target, [string]$what, [string]$after)
    T "send-keys -t $target `"ping -n 120 127.0.0.1`" Enter"
    Pane $target "TTL="
    $pids = @(Pings $target)
    Check ($pids.Count -eq 1) "$what`: one ping is running under the pane"
    if ($pids.Count -eq 0) { return }
    T "send-keys -t $target C-c"
    $gone = Gone $pids
    Check $gone "$what`: Ctrl+C stopped ping"
    if (-not $gone) { Stop-Process -Id $pids -Force -ErrorAction SilentlyContinue; Start-Sleep -Seconds 1 }
    # Why: cmd.exe and PowerShell throw away what is typed while they deal
    # with a Ctrl+C (in any terminal), so wait for the prompt as a person
    # would, and type the line again if it was lost all the same.
    AtPrompt $target
    for ($try = 1; $try -le 3; $try++) {
        T "send-keys -t $target `"$after`" Enter"
        if ($try -eq 3 -or (Has $target "still-here-123" 5)) { break }
        Write-Host "NOTE the shell lost the line, typing it again"
        T "send-keys -t $target Escape"
    }
    Pane $target "still-here-123"
}

T "-f /dev/null new-session -d -s t1 -x 100 -y 30"
T 'display-message -p "#{pid}"' -quiet
$server = [int]$script:text.Trim()

# cmd.exe, the default shell.
Stops "t1" "cmd.exe" "set X=here& call echo still-%X%-123"

# Windows PowerShell.
T "new-window -t t1 -n ps powershell -NoLogo -NoProfile"
Pane "t1:ps" "PS " 40
Stops "t1:ps" "PowerShell" "'still-' + 'here-123'"

# A program that is the pane's own command, with no shell prompt to come back to.
T 'new-window -t t1 -n own "ping -n 120 127.0.0.1"'
T 'set-option -t t1:own remain-on-exit on'
Pane "t1:own" "TTL="
$pids = @(Pings "t1:own")
Check ($pids.Count -eq 1) "pane command: one ping is running under the pane"
if ($pids.Count -gt 0) {
    T "send-keys -t t1:own C-c"
    $gone = Gone $pids
    Check $gone "pane command: Ctrl+C stopped ping"
    if (-not $gone) { Stop-Process -Id $pids -Force -ErrorAction SilentlyContinue }
}

# Jobs still run and the server is still there.
T 'run-shell "echo job-still-runs"' -expect "job-still-runs"
T 'display-message -p "#{pid}"' -expect "$server"
T "list-windows -t t1 -F `"#{window_name}`"" -expect "ps"

T "kill-server"
Start-Sleep -Seconds 1
T "ls" -code 1
foreach ($log in Get-ChildItem $work -Filter "*.log") {
    Write-Host "===== last lines of $($log.Name)"
    Get-Content $log.FullName -Tail 40 | ForEach-Object { Write-Host $_ }
}
Write-Host "checks that failed: $script:failed"
