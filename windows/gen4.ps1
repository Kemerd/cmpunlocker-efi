<#
Brings a CMP 170HX back to PCIe Gen4 after the NVIDIA driver has loaded on Windows.
EXPERIMENTAL: only run against a simulated card so far.

  .\gen4.ps1 -SetPci C:\pciutils\setpci.exe             do it once, now
  .\gen4.ps1 -SetPci C:\pciutils\setpci.exe -Install    do it at every startup
  .\gen4.ps1 -Uninstall                                 undo -Install

Same steps as linux/cmp-gen4.sh: set the target speed on both ends and retrain once, using
standard PCIe registers. If Gen4 doesn't hold, it goes back to Gen3. Nothing is burned.

Windows blocks these registers for normal programs, so this needs:
  - 64-bit setpci.exe from pciutils, with any DLLs it came with in the same folder
  - Microsoft's kldbgdrv.sys (part of WinDbg) in C:\Windows\System32
  - kernel debugging on: "bcdedit /debug on", then a restart. -Install does this after asking.
Debugging lowers Windows' security, and some games' anti-cheat refuses to run with it on.
#>
[CmdletBinding(DefaultParameterSetName = 'Run')]
param(
    [Parameter(Mandatory, ParameterSetName = 'Run')]
    [Parameter(Mandatory, ParameterSetName = 'Install')][string]$SetPci,
    [Parameter(ParameterSetName = 'Run')][ValidateRange(0, 600)][int]$Wait = 0,
    [Parameter(Mandatory, ParameterSetName = 'Install')][switch]$Install,
    [Parameter(Mandatory, ParameterSetName = 'Uninstall')][switch]$Uninstall
)
$ErrorActionPreference = 'Stop'
$TaskName = 'CMP 170HX Gen4'
$CardId = 'PCI\VEN_10DE&DEV_2082*'

function Read-Reg([string]$At, [string]$Reg) {
    $text = "$(& $script:Tool -A win32-kldbg -s $At $Reg)".Trim()
    if ($LASTEXITCODE -ne 0 -or $text -notmatch '^([0-9a-f]{4}|[0-9a-f]{8})$' -or $text -match '^f+$') {
        throw "Can't read $Reg on $At. Is kernel debugging on, and kldbgdrv.sys in System32?"
    }
    [Convert]::ToUInt32($text, 16)
}
function Write-Reg([string]$At, [string]$Assignment) {
    & $script:Tool -A win32-kldbg -s $At $Assignment | Out-Null
    if ($LASTEXITCODE -ne 0) { throw "Can't write $Assignment on $At." }
}
function Get-Link([string]$At) {
    $s = Read-Reg $At 'CAP_EXP+12.w'
    [pscustomobject]@{ Gen = $s -band 15; Width = ($s -shr 4) -band 63; Training = [bool]($s -band 0x800) }
}
function Set-Speed([string]$Port, [string]$Card, [int]$Gen) {
    Write-Reg $Port "CAP_EXP+30.w=000${Gen}:000f"
    Write-Reg $Card "CAP_EXP+30.w=000${Gen}:000f"
    Write-Reg $Port 'CAP_EXP+10.w=0020:0020'
    for ($i = 0; $i -lt 20; $i++) {
        Start-Sleep -Milliseconds 100
        if (-not (Get-Link $Port).Training) { break }
    }
    Start-Sleep -Milliseconds 500
}

# "01:00.0" style address, from what Windows knows about the device.
function Get-Address([string]$InstanceId) {
    $bus = (Get-PnpDeviceProperty -InstanceId $InstanceId -KeyName 'DEVPKEY_Device_BusNumber').Data
    $address = (Get-PnpDeviceProperty -InstanceId $InstanceId -KeyName 'DEVPKEY_Device_Address').Data
    if ($null -eq $bus -or $null -eq $address) { throw "Windows gave no PCI address for $InstanceId." }
    '{0:x2}:{1:x2}.{2}' -f [int]$bus, ([int]$address -shr 16), ([int]$address -band 0xffff)
}

function Restore-Gen4($Device) {
    $card = Get-Address $Device.InstanceId
    $parent = (Get-PnpDeviceProperty -InstanceId $Device.InstanceId -KeyName 'DEVPKEY_Device_Parent').Data
    if ("$parent" -notlike 'PCI\*') { throw "${card}: no upstream PCIe port found." }
    $port = Get-Address $parent

    # Make sure both addresses are what we think before writing anything.
    if ((Read-Reg $card '00.l') -ne 0x208210de) { throw "${card}: not a 10de:2082; nothing changed." }
    if (((Read-Reg $port '0e.w') -band 0x7f) -ne 1 -or
        ((Read-Reg $port '18.l') -shr 8 -band 0xff) -ne [Convert]::ToInt32($card.Substring(0, 2), 16)) {
        throw "${port}: not the port above $card; nothing changed."
    }

    $link = Get-Link $card
    if ($link.Gen -eq 4) { return "${card}: already Gen4 x$($link.Width)" }
    if (-not ((Read-Reg $card 'CAP_EXP+2c.l') -band 16)) {
        throw "${card}: the card isn't offering Gen4. Boot through CMPBOOT.EFI with pcie=0x4."
    }
    if (-not ((Read-Reg $port 'CAP_EXP+2c.l') -band 16)) { throw "${card}: this slot doesn't support Gen4." }
    if ($link.Gen -ne 3) { throw "${card}: link is Gen$($link.Gen), expected Gen3; left alone." }

    $problem = "Gen4 didn't hold"
    try {
        Set-Speed $port $card 4
        $after = Get-Link $card
        if ($after.Gen -eq 4 -and $after.Width -eq $link.Width) { return "${card}: Gen4 x$($after.Width)" }
    } catch { $problem = "$_" }
    try { Set-Speed $port $card 3 } catch { throw "${card}: $problem, and going back to Gen3 failed: $_" }
    throw "${card}: $problem; went back to Gen$((Get-Link $card).Gen)."
}

$user = [Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()
if (-not $user.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) {
    throw 'Run this in PowerShell opened as administrator.'
}
if (-not [Environment]::Is64BitProcess) { throw 'Use 64-bit PowerShell.' }
# The startup task runs as SYSTEM, so its files live where only administrators can write.
$home170 = Join-Path $env:ProgramFiles 'cmp-gen4'
$marker = Join-Path $home170 'debug-was-off'

if ($Uninstall) {
    Unregister-ScheduledTask -TaskName $TaskName -Confirm:$false -ErrorAction SilentlyContinue
    if (Test-Path -LiteralPath $marker) {
        & bcdedit.exe /debug off | Out-Null
        if ($LASTEXITCODE -ne 0) { throw 'Could not turn kernel debugging off; run "bcdedit /debug off".' }
        Write-Host 'Kernel debugging is off again after the next restart.'
    }
    if (Test-Path -LiteralPath $home170) { Remove-Item -LiteralPath $home170 -Recurse -Force }
    Write-Host 'Removed.'
    return
}

if (-not (Test-Path -LiteralPath $SetPci -PathType Leaf)) { throw "File not found: $SetPci" }
$script:Tool = (Resolve-Path -LiteralPath $SetPci).ProviderPath
if (-not (Test-Path -LiteralPath (Join-Path $env:windir 'System32\kldbgdrv.sys'))) {
    throw 'kldbgdrv.sys is missing. Install WinDbg from Microsoft and copy kldbgdrv.sys to C:\Windows\System32.'
}

if ($Install) {
    $debugOn = [bool](Get-ItemProperty 'HKLM:\SYSTEM\CurrentControlSet\Control' -Name SystemStartOptions).SystemStartOptions.ToUpper().Contains('DEBUG')
    if (-not $debugOn) {
        Write-Warning 'This turns on Windows kernel debugging. It lowers security, some anti-cheat blocks it, and BitLocker may ask for your recovery key.'
        if ((Read-Host 'Type YES to go on') -cne 'YES') { throw 'Stopped. Nothing was changed.' }
    }
    New-Item -ItemType Directory -Force $home170 | Out-Null
    $from = Split-Path $script:Tool
    Copy-Item -LiteralPath $script:Tool -Destination (Join-Path $home170 'setpci.exe') -Force
    Get-ChildItem -LiteralPath $from -Filter *.dll | Copy-Item -Destination $home170 -Force
    Copy-Item -LiteralPath $PSCommandPath -Destination (Join-Path $home170 'gen4.ps1') -Force
    if (-not $debugOn) {
        & bcdedit.exe /debug on | Out-Null
        if ($LASTEXITCODE -ne 0) { throw 'Could not turn kernel debugging on.' }
        New-Item -ItemType File -Force $marker | Out-Null
    }
    $run = "-NoProfile -NonInteractive -ExecutionPolicy Bypass -File `"$home170\gen4.ps1`" -SetPci `"$home170\setpci.exe`" -Wait 120"
    $exe = Join-Path $env:windir 'System32\WindowsPowerShell\v1.0\powershell.exe'
    Register-ScheduledTask -TaskName $TaskName -Force -User 'SYSTEM' -RunLevel Highest `
        -Action (New-ScheduledTaskAction -Execute $exe -Argument $run) `
        -Trigger (New-ScheduledTaskTrigger -AtStartup) | Out-Null
    Write-Host "Installed. Restart Windows; the result is written to $home170\gen4.log."
    return
}

$log = Join-Path $home170 'gen4.log'
function Say([string]$Text) {
    Write-Host $Text
    if (Test-Path -LiteralPath $home170) { Add-Content -LiteralPath $log -Value "$(Get-Date -Format s) $Text" }
}
$deadline = (Get-Date).AddSeconds($Wait)
do {
    $cards = @(Get-PnpDevice -PresentOnly -ErrorAction SilentlyContinue |
        Where-Object { $_.InstanceId -like $CardId -and $_.Status -eq 'OK' })
    if ($cards.Count -or (Get-Date) -ge $deadline) { break }
    Start-Sleep -Seconds 2
} while ($true)
if (-not $cards.Count) { Say 'No working CMP 170HX (10de:2082) found. Is its driver installed?'; exit 1 }
if ($Wait) { Start-Sleep -Seconds 10 }  # let the driver finish starting the card
$failed = 0
foreach ($device in $cards) {
    try { Say (Restore-Gen4 $device) } catch { Say "$_"; $failed = 1 }
}
exit $failed
