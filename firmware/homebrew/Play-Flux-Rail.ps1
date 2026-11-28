# SPDX-License-Identifier: GPL-2.0-or-later
$ErrorActionPreference = 'Stop'

$files = @('coppermine.exe', 'flux-rail-bios.bin', 'flux-rail.qcow2')
foreach ($name in $files) {
    if (-not (Test-Path -LiteralPath (Join-Path $PSScriptRoot $name) -PathType Leaf)) {
        throw "Missing $name. Extract the entire Flux Rail ZIP into a folder first."
    }
}

$session = Join-Path ([IO.Path]::GetTempPath()) ('CopperMine-FluxRail-' + [guid]::NewGuid().ToString('N'))
[void][IO.Directory]::CreateDirectory($session)
try {
    foreach ($name in $files) {
        Copy-Item -LiteralPath (Join-Path $PSScriptRoot $name) -Destination $session
    }
    Get-ChildItem -LiteralPath $PSScriptRoot -Filter '*.dll' -File |
        Copy-Item -Destination $session

    # CopperMine discovers coppermine.toml alongside its executable.
    # Relative paths avoid passing the user's extraction path through QEMU.
    @'
[general]
show_welcome = false

[general.updates]
check = false

[input.bindings]
port1 = "keyboard"

[sys.files]
bootrom_path = ''
flashrom_path = 'flux-rail-bios.bin'
eeprom_path = 'eeprom.bin'
'@ | Set-Content -LiteralPath (Join-Path $session 'coppermine.toml') -Encoding Ascii

    Write-Host 'Starting Flux Rail from its dedicated IDE hard disk...'
    $arguments = '-device lpc47m157 -serial stdio -drive if=ide,index=0,media=disk,format=qcow2,file=flux-rail.qcow2'
    $process = Start-Process -FilePath (Join-Path $session 'coppermine.exe') `
        -ArgumentList $arguments -WorkingDirectory $session -NoNewWindow -Wait -PassThru
    $result = $process.ExitCode
} finally {
    Remove-Item -LiteralPath $session -Recurse -Force -ErrorAction SilentlyContinue
}
exit $result
