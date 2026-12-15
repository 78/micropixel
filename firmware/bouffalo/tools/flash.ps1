# SPDX-License-Identifier: Apache-2.0
param(
    [Parameter(Mandatory=$true)][string]$Port,
    [Parameter(Mandatory=$true)][string]$SdkRoot,
    [string]$BuildDirectory,
    [string]$WslDistribution = 'Ubuntu',
    [int]$Baudrate = 500000,
    [switch]$ValidateOnly
)
$ErrorActionPreference = 'Stop'
$Profile = 'bl616cl'
$platformRoot = Split-Path -Parent $PSScriptRoot
if (-not $BuildDirectory) { $BuildDirectory = Join-Path $platformRoot "boards/$Profile/build" }
$buildRoot = (Resolve-Path -LiteralPath $BuildDirectory).Path
$sourceConfig = Join-Path $buildRoot 'flash_prog_cfg.ini'
$section = ''
$images = @{}
$addresses = @{}
$sourceLines = @(Get-Content -LiteralPath $sourceConfig)
foreach ($line in $sourceLines) {
    if ($line -match '^\[([^\]]+)\]') {
        $section = $Matches[1]
        if ($section -notin @('cfg','boot2','partition','FW')) { throw "Unexpected image section: $section" }
    }
    if ($line -match '^filedir\s*=\s*(.+)$') {
        $pattern = $Matches[1].Trim()
        if ($pattern.StartsWith('/')) {
            $pattern = "\\wsl.localhost\$WslDistribution" + $pattern.Replace('/', '\')
        } elseif (-not [System.IO.Path]::IsPathRooted($pattern)) {
            $pattern = Join-Path $buildRoot $pattern
        }
        $candidates = @(Get-ChildItem -Path $pattern -File)
        if ($candidates.Count -ne 1) { throw "Expected one image for [$section]: $pattern" }
        $images[$section] = $candidates[0]
    }
    if ($line -match '^address\s*=\s*(0x[0-9a-fA-F]+)') { $addresses[$section] = [Convert]::ToUInt32($Matches[1],16) }
}
$limits = @{boot2=0xE000; partition=0x2000; FW=0x370000}
$expected = @{boot2=0; partition=0xE000; FW=0x10000}
foreach ($name in @('boot2','partition','FW')) {
    if (-not $images.ContainsKey($name) -or -not $addresses.ContainsKey($name)) { throw "Missing image: $name" }
    if ($addresses[$name] -ne $expected[$name]) { throw "Unexpected image offset: $name" }
    if ($images[$name].Length -le 0 -or $images[$name].Length -gt $limits[$name]) { throw "Image exceeds its region: $name" }
}
if ($images['partition'].Length -ne 0x2000) { throw 'Expected two partition-table sectors' }
if ($images['FW'].Name -notlike "micropixel_${Profile}_*.bin") { throw 'Firmware profile mismatch' }
# The vendor tool cannot consume UNC paths. Stage only these validated images.
$stageRoot = Join-Path ([System.IO.Path]::GetTempPath()) ('micropixel-' + [guid]::NewGuid().ToString('N'))
New-Item -ItemType Directory -Path $stageRoot | Out-Null
$section = ''
$staged = foreach ($line in $sourceLines) {
    if ($line -match '^\[([^\]]+)\]') { $section = $Matches[1] }
    if ($line -match '^filedir\s*=') {
        $destination = Join-Path $stageRoot $images[$section].Name
        Copy-Item -LiteralPath $images[$section].FullName -Destination $destination
        'filedir = ' + $destination.Replace('\','/')
    } else { $line }
}
$config = Join-Path $stageRoot 'flash_windows.ini'
[System.IO.File]::WriteAllLines($config, [string[]]$staged)
if ($ValidateOnly) {
    foreach ($name in @('boot2','partition','FW')) { '{0}: {1} ({2} bytes)' -f $name,$images[$name].Name,$images[$name].Length }
    return
}
if ($Port -notin [System.IO.Ports.SerialPort]::GetPortNames()) { throw "Programming port unavailable: $Port" }
$tool = Join-Path $SdkRoot 'tools/bflb_tools/bouffalo_flash_cube/BLFlashCommand.exe'
$stdoutLog = Join-Path $buildRoot 'flash.stdout.log'
$stderrLog = Join-Path $buildRoot 'flash.stderr.log'
$arguments = @('--interface=uart','--reset',"--port=$Port", "--baudrate=$Baudrate", "--chipname=$Profile", "--config=$config", "--config_filedir=$stageRoot")
$process = Start-Process -FilePath $tool -ArgumentList $arguments -WindowStyle Hidden -PassThru -Wait -RedirectStandardOutput $stdoutLog -RedirectStandardError $stderrLog
Get-Content -LiteralPath $stdoutLog
Get-Content -LiteralPath $stderrLog
if ($process.ExitCode -ne 0 -or
    -not (Select-String -LiteralPath $stdoutLog, $stderrLog -Pattern 'All programming completed successfully' -Quiet)) {
    throw "Flash programming did not complete successfully (exit code $($process.ExitCode))"
}
