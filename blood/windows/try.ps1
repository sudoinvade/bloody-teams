# Starts the program, opens the sign-in page, checks that the browser gets the whole address,
# and answers in place of Microsoft's page with a made-up code. The program then has to reach the
# real Microsoft through curl and show its refusal. Nothing here is a real account.
param(
    [Parameter(Mandatory)][string]$Program,
    [Parameter(Mandatory)][string]$Pictures
)
$ErrorActionPreference = 'Stop'
New-Item -ItemType Directory -Force $Pictures | Out-Null
$Pictures = (Resolve-Path $Pictures).Path
Add-Type -AssemblyName System.Drawing, System.Web, UIAutomationClient, UIAutomationTypes
Add-Type @'
using System; using System.Runtime.InteropServices;
public struct Spot { public int X, Y; }
public struct Box { public int L, T, R, B; }
public static class Win {
  [DllImport("user32.dll")] public static extern bool SetProcessDpiAwarenessContext(IntPtr c);
  [DllImport("user32.dll")] public static extern bool ClientToScreen(IntPtr h, ref Spot p);
  [DllImport("user32.dll")] public static extern bool GetClientRect(IntPtr h, out Box r);
  [DllImport("user32.dll")] public static extern uint GetDpiForWindow(IntPtr h);
  [DllImport("user32.dll")] public static extern bool SetWindowPos(IntPtr h, IntPtr after, int x, int y, int w, int t, uint f);
  [DllImport("user32.dll")] public static extern bool SetCursorPos(int x, int y);
  [DllImport("user32.dll")] public static extern void mouse_event(uint f, uint x, uint y, uint d, UIntPtr e);
}
'@
[void][Win]::SetProcessDpiAwarenessContext([IntPtr]::new(-4))
try { Set-DisplayResolution -Width 1920 -Height 1080 -Force } catch { Write-Host "The screen keeps its size: $_" }

$env:BLOODY_TEAMS_CLIENT = '11111111-89ab-cdef-0123-456789abcdef'
$env:BLOODY_TEAMS_TENANT = 'fedcba98-7654-3210-fedc-ba9876543210'
$app = Start-Process (Resolve-Path $Program).Path -PassThru
$handle = [IntPtr]::Zero
foreach ($i in 1..60) {
    Start-Sleep -Milliseconds 500
    $app.Refresh()
    if ($app.HasExited) { throw "The program ended by itself with $($app.ExitCode)." }
    if ($app.MainWindowHandle -ne [IntPtr]::Zero) { $handle = $app.MainWindowHandle; break }
}
if ($handle -eq [IntPtr]::Zero) { throw 'No window came up.' }
# On top, at the corner, in the size it has.
[void][Win]::SetWindowPos($handle, [IntPtr]::new(-1), 0, 0, 0, 0, 1)
Start-Sleep 3

function Picture([string]$name) {
    $r = New-Object Box; [void][Win]::GetClientRect($handle, [ref]$r)
    $p = New-Object Spot; [void][Win]::ClientToScreen($handle, [ref]$p)
    $image = New-Object System.Drawing.Bitmap $r.R, $r.B
    $g = [System.Drawing.Graphics]::FromImage($image)
    $g.CopyFromScreen($p.X, $p.Y, 0, 0, $image.Size)
    $image.Save("$Pictures\$name.png")
    $colors = New-Object 'System.Collections.Generic.HashSet[int]'
    for ($x = 0; $x -lt $r.R; $x += 5) { for ($y = 0; $y -lt $r.B; $y += 5) { [void]$colors.Add($image.GetPixel($x, $y).ToArgb()) } }
    $g.Dispose(); $image.Dispose()
    Write-Host "::notice title=$name::$($r.R) x $($r.B), $($colors.Count) colors, dpi $([Win]::GetDpiForWindow($handle))"
    if ($colors.Count -lt 20) { throw "The picture $name is empty." }
}
function Click([int]$x, [int]$y) {
    $scale = [Win]::GetDpiForWindow($handle) / 96
    $p = New-Object Spot; [void][Win]::ClientToScreen($handle, [ref]$p)
    [void][Win]::SetCursorPos($p.X + $x * $scale, $p.Y + $y * $scale)
    Start-Sleep -Milliseconds 300
    [Win]::mouse_event(2, 0, 0, 0, [UIntPtr]::Zero); Start-Sleep -Milliseconds 80
    [Win]::mouse_event(4, 0, 0, 0, [UIntPtr]::Zero); Start-Sleep 1
}

try {
    Picture '1-start'
    Click 1080 23
    Picture '2-sign-in'
    Click 620 515
    $url = $null
    foreach ($i in 1..40) {
        Start-Sleep -Milliseconds 500
        $line = Get-CimInstance Win32_Process | Where-Object { $_.CommandLine -match 'oauth2/v2.0/authorize' -and $_.Name -ne 'rundll32.exe' } | Select-Object -First 1
        if ($line) { $url = [regex]::Match($line.CommandLine, 'https://login\.microsoftonline\.com/[^"\s]+').Value; break }
    }
    Picture '3-waiting'
    if (-not $url) { throw 'The browser did not get the address.' }
    # A browser that ends together with its starter would be gone by now.
    Start-Sleep 5
    if (-not (Get-Process -Id $line.ProcessId -ErrorAction SilentlyContinue)) { throw 'The browser closed again.' }
    $query = [System.Web.HttpUtility]::ParseQueryString(([uri]$url).Query)
    foreach ($name in 'client_id', 'redirect_uri', 'state', 'code_challenge', 'scope') { if (-not $query[$name]) { throw "The address lost $name." } }
    if ($query['client_id'] -ne $env:BLOODY_TEAMS_CLIENT -or -not $url.Contains("/$env:BLOODY_TEAMS_TENANT/")) { throw "The address has the wrong ids: $url" }
    Write-Host "::notice title=browser::$($line.Name) got the whole address"
    $page = Invoke-WebRequest "$($query['redirect_uri'])/?code=made-up&state=$($query['state'])" -UseBasicParsing
    if ($page.Content -notmatch 'go back to Bloody Teams') { throw 'The browser page looks wrong.' }
    # What a screen reader would hear.
    $said = ''
    foreach ($i in 1..30) {
        Start-Sleep 1
        if ($app.HasExited) { throw 'The program ended during the sign-in.' }
        $all = [System.Windows.Automation.AutomationElement]::FromHandle($handle).FindAll('Descendants', [System.Windows.Automation.Condition]::TrueCondition)
        $said = @($all | ForEach-Object { $_.Current.Name }) -join ' | '
        if ($said -match 'Microsoft refused the sign-in|No connection') { break }
    }
    Picture '4-refused'
    Write-Host "The window says: $said"
    if ($said -notmatch 'Microsoft refused the sign-in: AADSTS') { throw 'The program did not show the refusal of Microsoft.' }
    [void]$app.CloseMainWindow()
    if (-not $app.WaitForExit(5000)) { throw 'The program did not close.' }
    if ($app.ExitCode -ne 0) { throw "The program ended with $($app.ExitCode)." }
} finally {
    if (-not $app.HasExited) { $app.Kill() }
}
