<#
Installs the CMP 170HX preboot unlock next to Windows. EXPERIMENTAL: not yet run on a real PC.

  .\install.ps1 -Efi C:\path\cmp-preboot.efi            unlock on the next boot only
  .\install.ps1 -Efi C:\path\cmp-preboot.efi -Always    unlock on every boot
  .\install.ps1 -Uninstall                              remove the boot entry and files

Needs an administrator PowerShell, UEFI boot and Secure Boot off. It adds its own boot entry
and leaves the Windows one in place. It never restarts the PC and never burns fuses.
#>
[CmdletBinding(DefaultParameterSetName = 'Install')]
param(
    [Parameter(Mandatory, ParameterSetName = 'Install')][string]$Efi,
    [Parameter(ParameterSetName = 'Install')][string]$Config = (Join-Path $PSScriptRoot 'config.txt'),
    [Parameter(ParameterSetName = 'Install')][switch]$Always,
    [Parameter(Mandatory, ParameterSetName = 'Uninstall')][switch]$Uninstall
)
$ErrorActionPreference = 'Stop'
$EntryName = 'CMP 170HX unlock'
$EntryPath = '\EFI\CMPPREBOOT\CMPBOOT.EFI'

function Invoke-Bcd {
    $out = & bcdedit.exe @args 2>&1
    if ($LASTEXITCODE -ne 0) { throw "bcdedit $args failed: $out" }
    $out
}

# Finds our entry by its path, so it works in any Windows language.
function Get-UnlockEntry {
    $blocks = ((Invoke-Bcd /enum firmware) -join "`n") -split "`n\s*`n"
    foreach ($block in $blocks) {
        if ($block.ToLower().Contains($EntryPath.ToLower()) -and
            $block -match '\{[0-9a-fA-F]{8}(-[0-9a-fA-F]{4}){3}-[0-9a-fA-F]{12}\}') { $Matches[0] }
    }
}

$user = [Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()
if (-not $user.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) {
    throw 'Run this in PowerShell opened as administrator.'
}
if ($env:firmware_type -ne 'UEFI') { throw 'Windows must be booted in UEFI mode.' }

if (-not $Uninstall) {
    foreach ($file in $Efi, $Config) {
        if (-not (Test-Path -LiteralPath $file -PathType Leaf)) { throw "File not found: $file" }
    }
    $stream = [IO.File]::OpenRead((Resolve-Path -LiteralPath $Efi).ProviderPath)
    try { $magic = $stream.ReadByte(), $stream.ReadByte() } finally { $stream.Dispose() }
    if ($magic[0] -ne 0x4D -or $magic[1] -ne 0x5A) { throw "$Efi is not an EFI program." }

    $secureBoot = $false
    try { $secureBoot = Confirm-SecureBootUEFI } catch { Write-Warning "Couldn't read the Secure Boot state: $_" }
    if ($secureBoot) { throw 'Secure Boot is on. Turn it off in the BIOS first; the unlock program is not signed.' }

    $bitlocker = $null
    try { $bitlocker = Get-BitLockerVolume -MountPoint $env:SystemDrive } catch { }
    if ($bitlocker -and "$($bitlocker.ProtectionStatus)" -eq 'On') {
        Write-Warning 'BitLocker is on. Changing how the PC boots can make it ask for your recovery key.'
        if ((Read-Host 'Type YES if you have the recovery key') -cne 'YES') { throw 'Stopped. Nothing was changed.' }
    }
}

$letter = [char[]](90..68) | Where-Object { -not (Test-Path "${_}:\") } | Select-Object -First 1
if (-not $letter) { throw 'No free drive letter for the EFI partition.' }
$esp = "${letter}:"
& mountvol.exe $esp /S
if ($LASTEXITCODE -ne 0) { throw 'Could not open the EFI partition.' }
try {
    $dir = "$esp\EFI\CMPPREBOOT"
    if ($Uninstall) {
        foreach ($id in @(Get-UnlockEntry)) { Invoke-Bcd /delete $id | Out-Null }
        if (Test-Path -LiteralPath $dir) { Remove-Item -LiteralPath $dir -Recurse -Force }
        Write-Host 'Removed. Shut down fully to return the card to stock.'
        return
    }

    if (-not (Test-Path -LiteralPath "$esp\EFI\Microsoft\Boot\bootmgfw.efi")) {
        throw 'The Windows boot loader is not on this EFI partition. Nothing was changed.'
    }
    New-Item -ItemType Directory -Force $dir | Out-Null
    $backup = "$dir\backups\$(Get-Date -Format yyyyMMdd-HHmmss)"
    foreach ($name in 'CMPBOOT.EFI', 'config.txt', 'boot.cfg') {
        if (Test-Path -LiteralPath "$dir\$name") {
            New-Item -ItemType Directory -Force $backup | Out-Null
            Copy-Item -LiteralPath "$dir\$name" -Destination $backup
        }
    }
    Copy-Item -LiteralPath $Efi -Destination "$dir\CMPBOOT.EFI" -Force
    Copy-Item -LiteralPath $Config -Destination "$dir\config.txt" -Force
    Copy-Item -LiteralPath (Join-Path $PSScriptRoot 'boot.cfg') -Destination "$dir\boot.cfg" -Force

    $id = @(Get-UnlockEntry) | Select-Object -First 1
    if (-not $id) {
        $created = (Invoke-Bcd /copy '{bootmgr}' /d $EntryName) -join ' '
        if ($created -notmatch '\{[0-9a-fA-F-]{36}\}') { throw "No boot entry was created: $created" }
        $id = $Matches[0]
        try { Invoke-Bcd /set $id path $EntryPath | Out-Null }
        catch { Invoke-Bcd /delete $id | Out-Null; throw }
    }
    if ($Always) {
        Invoke-Bcd /set '{fwbootmgr}' displayorder $id /addfirst | Out-Null
        Write-Host 'Installed. The unlock runs on every boot.'
    } else {
        Invoke-Bcd /set '{fwbootmgr}' bootsequence $id | Out-Null
        Write-Host 'Installed for the next boot only. If it works, run this again with -Always.'
    }
    Write-Host 'Save your work and restart. The result is logged in \EFI\CMPPREBOOT\probe.log on the EFI partition.'
} finally {
    & mountvol.exe $esp /D | Out-Null
}
