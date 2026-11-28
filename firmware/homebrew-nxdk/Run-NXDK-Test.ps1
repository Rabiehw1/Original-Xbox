# SPDX-License-Identifier: GPL-2.0-or-later
$ErrorActionPreference = 'Stop'

$files = @('coppermine.exe', 'nxdk-test-bios.bin', 'nxdk-test.qcow2')
foreach ($name in $files) {
    if (-not (Test-Path -LiteralPath (Join-Path $PSScriptRoot $name) -PathType Leaf)) {
        throw "Missing $name. Extract the test kit next to coppermine.exe."
    }
}

$id = [guid]::NewGuid().ToString('N')
$session = Join-Path ([IO.Path]::GetTempPath()) ("CopperMine-NXDK-" + $id)
[void][IO.Directory]::CreateDirectory($session)
try {
    foreach ($name in $files) {
        Copy-Item -LiteralPath (Join-Path $PSScriptRoot $name) -Destination $session
    }
    Get-ChildItem -LiteralPath $PSScriptRoot -Filter '*.dll' -File |
        Copy-Item -Destination $session

    @'
[general]
show_welcome = false

[general.updates]
check = false

[input.bindings]
port1 = "keyboard"

[sys.files]
bootrom_path = ''
flashrom_path = 'nxdk-test-bios.bin'
eeprom_path = 'eeprom.bin'
'@ | Set-Content -LiteralPath (Join-Path $session 'coppermine.toml') -Encoding Ascii

    Write-Host 'D-pad demo: move with the arrow keys and press B to exit.'
    Write-Host 'Look for NXDK PLAYABLE PASS in this console after moving and exiting.'
    Write-Host 'The original probe instead prints NXDK HOME BREW PASS automatically.'
    $launchArguments = '-device lpc47m157 -serial stdio -drive if=ide,index=0,media=disk,format=qcow2,file=nxdk-test.qcow2'
    $process = Start-Process -FilePath (Join-Path $session 'coppermine.exe') `
        -ArgumentList $launchArguments -WorkingDirectory $session -NoNewWindow -Wait -PassThru
    $result = $process.ExitCode
    $logs = Join-Path $session 'logs'
    if (Test-Path -LiteralPath $logs -PathType Container) {
        $report = Join-Path $env:LOCALAPPDATA ("CopperMine\NXDK-Test\" + $id)
        [void][IO.Directory]::CreateDirectory($report)
        Copy-Item -LiteralPath $logs -Destination $report -Recurse
        Write-Host "Test logs saved in $report"
    }
} finally {
    Remove-Item -LiteralPath $session -Recurse -Force -ErrorAction SilentlyContinue
}
exit $result
