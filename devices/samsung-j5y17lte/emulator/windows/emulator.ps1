# The Galaxy J5 emulator's control window. Everything stays in this folder:
# no installation, no administrator rights, nothing is written to a real phone.
param([switch]$SelfTest, [string]$Out = '.')

$ErrorActionPreference = 'Stop'
$Files = $PSScriptRoot
$Root = Split-Path $Files
$Card = Join-Path $Root 'microSD'
$Data = Join-Path $Root 'phone'
$Disk = Join-Path $Data 'phone.qcow2'
$CardImage = Join-Path $Data 'microsd.img'
$Log = Join-Path $Data 'log.txt'
$Port = 45017
$script:Phone = $null

function Run-Tool([string]$Exe, [string[]]$Arguments) {
    $out = & (Join-Path $Files $Exe) @Arguments 2>&1 | Out-String
    if ($LASTEXITCODE -ne 0) { throw "$Exe failed:`n$out" }
    $out
}

function Test-PhoneOn { $script:Phone -and -not $script:Phone.HasExited }

function New-Phone {
    New-Item -ItemType Directory -Force $Data, $Card | Out-Null
    Copy-Item (Join-Path $Files 'new-phone.qcow2') $Disk -Force
}

# The microSD folder as a real card: 4 GB, FAT32 (32 GB is the usual size, the
# phone does not care)
function New-Card {
    $items = @(Get-ChildItem -LiteralPath $Card -File)
    $total = ($items | Measure-Object Length -Sum).Sum
    if ($total -gt 3.8GB) { throw 'The microSD folder holds more than 3.8 GB. Please remove something.' }
    $stamp = ($items | Sort-Object Name | ForEach-Object { "$($_.Name)|$($_.Length)|$($_.LastWriteTimeUtc.Ticks)" }) -join "`n"
    $stampFile = "$CardImage.txt"
    if ((Test-Path $CardImage) -and (Test-Path $stampFile) -and
        ([IO.File]::ReadAllText($stampFile) -eq $stamp)) { return }
    Remove-Item $CardImage, $stampFile -Force -ErrorAction SilentlyContinue
    [IO.File]::Create($CardImage).Close()
    & fsutil.exe sparse setflag $CardImage | Out-Null
    $size = 4GB; $first = 2048; $sectors = $size / 512 - $first
    $f = [IO.File]::Open($CardImage, 'Open', 'ReadWrite')
    try {
        $f.SetLength($size)
        $mbr = New-Object byte[] 512
        $mbr[446 + 4] = 0x0c
        [BitConverter]::GetBytes([uint32]$first).CopyTo($mbr, 446 + 8)
        [BitConverter]::GetBytes([uint32]$sectors).CopyTo($mbr, 446 + 12)
        $mbr[510] = 0x55; $mbr[511] = 0xaa
        $f.Write($mbr, 0, 512)
    } finally { $f.Close() }
    $env:MTOOLS_SKIP_CHECK = '1'
    Run-Tool 'mformat.exe' @('-i', "$CardImage@@1M", '-F', '-T', "$sectors", '-h', '255', '-s', '63', '-v', 'MICROSD', '::') | Out-Null
    foreach ($i in $items) {
        Run-Tool 'mcopy.exe' @('-i', "$CardImage@@1M", $i.FullName, '::/') | Out-Null
    }
    [IO.File]::WriteAllText($stampFile, $stamp)
}

function Start-Phone([string]$Mode, [string]$Display = 'sdl,grab-mod=rctrl') {
    if (Test-PhoneOn) { throw 'The phone is already on.' }
    if (-not (Test-Path $Disk)) { New-Phone }
    New-Card
    $a = "-M galaxy-j5-2017,start=$Mode -m 2G -accel tcg,thread=multi,tb-size=512 " +
        "-name `"Galaxy J5 emulator`" -display $Display -serial `"file:$Log`" " +
        "-qmp tcp:127.0.0.1:$Port,server=on,wait=off " +
        "-drive `"if=sd,index=0,file=$Disk,format=qcow2,discard=unmap,cache=writeback`" " +
        "-drive `"if=sd,index=1,file=$CardImage,format=raw`""
    $p = New-Object Diagnostics.ProcessStartInfo
    $p.FileName = Join-Path $Files 'qemu-system-aarch64.exe'
    $p.Arguments = $a
    $p.WorkingDirectory = $Files
    $p.UseShellExecute = $false
    $p.CreateNoWindow = $true
    $p.RedirectStandardError = $true
    $script:Phone = [Diagnostics.Process]::Start($p)
    $script:Messages = $script:Phone.StandardError.ReadToEndAsync()
}

# Why the emulator ended, in its own words
function Get-Ending {
    $m = if ($script:Messages -and $script:Messages.Wait(2000)) { $script:Messages.Result.Trim() } else { '' }
    "The emulator ended (code $($script:Phone.ExitCode)). $m"
}

# The first start can take a while: Windows checks every new program
function Wait-Phone([int]$Seconds = 120) {
    $end = (Get-Date).AddSeconds($Seconds)
    while ($true) {
        if (-not (Test-PhoneOn)) { throw (Get-Ending) }
        try { Send-Phone 'query-status' | Out-Null; return } catch {
            if ((Get-Date) -gt $end) { throw "The emulator did not answer in $Seconds seconds: $_" }
        }
        Start-Sleep 1
    }
}

# One command to the running emulator (QEMU's QMP), its answer as an object
function Send-Phone([string]$Command, $Arguments = @{}) {
    $c = New-Object Net.Sockets.TcpClient
    $c.Connect('127.0.0.1', $Port)
    try {
        $c.ReceiveTimeout = 10000
        $s = $c.GetStream()
        $r = New-Object IO.StreamReader($s)
        $w = New-Object IO.StreamWriter($s)
        $w.AutoFlush = $true
        $null = $r.ReadLine()
        foreach ($m in @{execute = 'qmp_capabilities' }, @{execute = $Command; arguments = $Arguments }) {
            $w.WriteLine(($m | ConvertTo-Json -Depth 8 -Compress))
            do { $l = $r.ReadLine() } while ($l -and $l -notmatch '^\{"(return|error)"')
        }
        if (-not $l) { return }
        $o = $l | ConvertFrom-Json
        if ($o.error) { throw $o.error.desc }
        $o.return
    } finally { $c.Close() }
}

function Send-Keys([string[]]$Keys, [int]$Milliseconds = 200) {
    Send-Phone 'send-key' @{
        keys = @($Keys | ForEach-Object { @{type = 'qcode'; data = $_ } }); 'hold-time' = $Milliseconds
    } | Out-Null
}

function Save-Picture([string]$Path) {
    Send-Phone 'screendump' @{filename = $Path; format = 'png' } | Out-Null
}

# What Odin does on the real phone: write an image over a partition
function Write-Partition([string]$Name, [string]$Image) {
    if (Test-PhoneOn) { throw 'Turn the phone off first.' }
    if (-not (Test-Path $Disk)) { New-Phone }
    $part = (Get-Content (Join-Path $Files 'partitions.txt') | ForEach-Object { , ($_ -split ' ') } |
        Where-Object { $_[0] -eq $Name })
    $length = (Get-Item -LiteralPath $Image).Length
    $head = New-Object byte[] 8
    $f = [IO.File]::OpenRead($Image); $null = $f.Read($head, 0, 8); $f.Close()
    if ([Text.Encoding]::ASCII.GetString($head) -ne 'ANDROID!') { throw 'This is not a boot or recovery image (.img).' }
    if ($length -gt [int64]$part[2]) { throw "This image is too big for the phone's $Name partition." }
    $copy = Join-Path $Data 'flash.img'      # a plain name, and a length in whole blocks
    Copy-Item -LiteralPath $Image $copy -Force
    $f = [IO.File]::OpenWrite($copy); $f.SetLength([math]::Ceiling($length / 4096) * 4096); $length = $f.Length; $f.Close()
    try {
        Push-Location $Data
        $o = Run-Tool 'qemu-io.exe' @('-f', 'qcow2', '-c', "write -s flash.img $($part[1]) $length", 'phone.qcow2')
        if ($o -notmatch "wrote $length/$length") { throw $o }
    } finally { Pop-Location; Remove-Item $copy -Force }
}

if ($SelfTest) {
    New-Phone
    Set-Content (Join-Path $Card 'a file with a long name.txt') 'hello'
    New-Card
    $list = Run-Tool 'mdir.exe' @('-b', '-i', "$CardImage@@1M", '::/')
    if ($list -notmatch 'a file with a long name.txt') { throw "card: $list" }
    Write-Partition 'RECOVERY' (Join-Path $Files 'shrp-emulator.img')
    Start-Phone 'recovery' 'none'
    try {
        $began = Get-Date
        try { Wait-Phone } catch {
            # what it is doing instead: processor time, threads, libraries, error windows
            $script:Phone.Refresh()
            $script:Phone | Format-List Id, HasExited, Responding, CPU, WorkingSet64, MainWindowTitle | Out-String
            $script:Phone.Threads | Group-Object ThreadState, WaitReason | Format-Table Count, Name -AutoSize | Out-String
            $script:Phone.Modules | ForEach-Object FileName | Out-String
            Get-Process | Where-Object { $_.MainWindowTitle -or $_.Name -match 'WerFault' } | Format-Table Name, MainWindowTitle | Out-String
            Get-WinEvent -FilterHashtable @{LogName = 'Application'; StartTime = $began.AddMinutes(-1) } -MaxEvents 5 -ErrorAction SilentlyContinue | Format-List Message | Out-String
            throw
        }
        "answered after $([int]((Get-Date) - $began).TotalSeconds) s"
        foreach ($n in 1..12) {
            Start-Sleep 10
            if (-not (Test-PhoneOn)) { throw (Get-Ending) }
            Save-Picture (Join-Path (Resolve-Path $Out) "windows-$n.png")
        }
        Send-Keys @('f3')
    } finally { if (Test-PhoneOn) { $script:Phone.Kill(); $script:Phone.WaitForExit() } }
    $said = Get-Ending
    if ($said -match 'j5: ') { throw $said }
    # SHRP's first screen, not an empty or a text one (3 kB). The later pictures
    # are black: SHRP turns the screen off after a minute
    $size = (Get-ChildItem (Join-Path $Out 'windows-*.png') | Measure-Object Length -Maximum).Maximum
    if ($size -lt 15000) { throw "SHRP did not come up: the picture has only $size bytes" }
    # The window itself, as it opens for the user
    Start-Phone 'recovery'
    try {
        Start-Sleep 20
        if (-not (Test-PhoneOn)) { throw (Get-Ending) }
    } finally { if (Test-PhoneOn) { $script:Phone.Kill(); $script:Phone.WaitForExit() } }
    'self-test passed'
    exit 0
}

Add-Type -AssemblyName System.Windows.Forms, System.Drawing
[Windows.Forms.Application]::EnableVisualStyles()
$form = New-Object Windows.Forms.Form
$form.Text = 'Galaxy J5 emulator'
$form.FormBorderStyle = 'FixedSingle'
$form.MaximizeBox = $false
$form.AutoSize = $true
$form.AutoSizeMode = 'GrowAndShrink'
$form.Font = New-Object Drawing.Font('Segoe UI', 10)
$form.StartPosition = 'Manual'
$form.Location = New-Object Drawing.Point(20, 20)
$panel = New-Object Windows.Forms.FlowLayoutPanel
$panel.FlowDirection = 'TopDown'
$panel.AutoSize = $true
$panel.Padding = New-Object Windows.Forms.Padding(12)
$form.Controls.Add($panel)
$status = New-Object Windows.Forms.Label
$status.AutoSize = $true
$status.MaximumSize = New-Object Drawing.Size(300, 0)

function Invoke-Safely([scriptblock]$Do) {
    $form.UseWaitCursor = $true
    try { & $Do }
    catch { [Windows.Forms.MessageBox]::Show($_.Exception.Message, 'Galaxy J5 emulator', 'OK', 'Warning') | Out-Null }
    finally { $form.UseWaitCursor = $false }
}
function Add-Title([string]$Text) {
    $l = New-Object Windows.Forms.Label
    $l.Text = $Text; $l.AutoSize = $true
    $l.Font = New-Object Drawing.Font('Segoe UI Semibold', 10)
    $l.Margin = New-Object Windows.Forms.Padding(3, 10, 3, 2)
    $panel.Controls.Add($l)
}
function Add-Button([string]$Text, [scriptblock]$Do) {
    $b = New-Object Windows.Forms.Button
    $b.Text = $Text; $b.Width = 300; $b.Height = 34; $b.TextAlign = 'MiddleLeft'
    $b.Tag = $Do
    $b.Add_Click({ Invoke-Safely $this.Tag })
    $panel.Controls.Add($b)
    $b
}

$panel.Controls.Add($status)
Add-Title 'Turn on'
$off = @(
    (Add-Button 'Turn on (Cheip OS)' { $status.Text = 'Preparing the microSD card...'; $form.Refresh(); Start-Phone 'system' }),
    (Add-Button 'Turn on in recovery (SHRP)' { $status.Text = 'Preparing the microSD card...'; $form.Refresh(); Start-Phone 'recovery' }))
Add-Title "The phone's buttons"
$on = @(
    (Add-Button 'Power, short press (F1)' { Send-Keys @('f1') }),
    (Add-Button 'Power, held for 3 seconds' { Send-Keys @('f1') 3000 }),
    (Add-Button 'Home (F2)' { Send-Keys @('f2') }),
    (Add-Button 'Volume up (F3)' { Send-Keys @('f3') }),
    (Add-Button 'Volume down (F4)' { Send-Keys @('f4') }),
    (Add-Button 'Pull the battery out (off at once)' { $script:Phone.Kill(); $script:Phone.WaitForExit() }),
    (Add-Button 'Save a picture of the screen' {
            $f = Join-Path $Root ('screen ' + (Get-Date -Format 'yyyy-MM-dd HH-mm-ss') + '.png')
            Save-Picture $f; $status.Text = "Saved: $f" }))
Add-Title 'While the phone is off'
$off += @(
    (Add-Button 'Open the microSD folder' { New-Item -ItemType Directory -Force $Card | Out-Null; Start-Process explorer.exe "`"$Card`"" }),
    (Add-Button 'Flash an image, like Odin does...' {
            $d = New-Object Windows.Forms.OpenFileDialog
            $d.Filter = 'Boot or recovery image (*.img)|*.img'
            $d.InitialDirectory = $Card
            if ($d.ShowDialog() -ne 'OK') { return }
            $a = [Windows.Forms.MessageBox]::Show("Where does this image go?`n`nYes: BOOT (starts Cheip OS)`nNo: RECOVERY",
                'Flash an image', 'YesNoCancel', 'Question')
            if ($a -eq 'Cancel') { return }
            $where = if ($a -eq 'Yes') { 'BOOT' } else { 'RECOVERY' }
            Write-Partition $where $d.FileName
            $status.Text = "Written to the emulated phone's $where."
            [Windows.Forms.MessageBox]::Show("Done: written to the emulated phone's $where.", 'Galaxy J5 emulator') | Out-Null }),
    (Add-Button 'Start over with a new phone' {
            if ([Windows.Forms.MessageBox]::Show('This erases everything on the emulated phone. The microSD folder stays. Go on?',
                    'New phone', 'YesNo', 'Question') -eq 'Yes') { New-Phone; $status.Text = 'A new phone, with SHRP and no system yet.' } }))

$timer = New-Object Windows.Forms.Timer
$timer.Interval = 500
$script:Was = $null
$timer.Add_Tick({
        $is = [bool](Test-PhoneOn)
        if ($is -ne $script:Was) {
            $script:Was = $is
            foreach ($b in $on) { $b.Enabled = $is }
            foreach ($b in $off) { $b.Enabled = -not $is }
            $status.Text = if ($is) { "The phone is on. Mouse = finger.`nStarting takes a few minutes: it is slower than the real phone." }
            elseif ($script:Phone -and $script:Phone.ExitCode -gt 0) { "The phone is off.`n" + (Get-Ending) }
            else { 'The phone is off.' }
        }
    })
$timer.Start()
$form.Add_FormClosing({
        if (Test-PhoneOn) {
            if ([Windows.Forms.MessageBox]::Show('The phone is still on. Turn it off and close?', 'Galaxy J5 emulator', 'YesNo', 'Question') -ne 'Yes') { $_.Cancel = $true }
            else { $script:Phone.Kill() }
        }
    })
[Windows.Forms.Application]::Run($form)
