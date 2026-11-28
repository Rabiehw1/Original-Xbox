# SPDX-License-Identifier: GPL-2.0-or-later
$ErrorActionPreference = 'Stop'

$exe = Join-Path $PSScriptRoot 'coppermine.exe'
$bios = Join-Path $PSScriptRoot 'flux-rail-bios.bin'
$disk = Join-Path $PSScriptRoot 'flux-rail.qcow2'
foreach ($file in @($exe, $bios, $disk)) {
    if (-not (Test-Path -LiteralPath $file -PathType Leaf)) {
        throw "Missing $file. Extract Flux Rail beside coppermine.exe."
    }
}

$session = Join-Path ([IO.Path]::GetTempPath()) ('CopperMine-FluxRail-' + [guid]::NewGuid().ToString('N'))
[void][IO.Directory]::CreateDirectory($session)
try {
    $config = Join-Path $session 'flux-rail.toml'
    $flash = $bios.Replace('\', '/') | ConvertTo-Json -Compress
    $eeprom = (Join-Path $session 'eeprom.bin').Replace('\', '/') | ConvertTo-Json -Compress
    $toml = @(
        '[general]'
        'show_welcome = false'
        ''
        '[general.updates]'
        'check = false'
        ''
        '[input.bindings]'
        'port1 = "keyboard"'
        ''
        '[sys.files]'
        "bootrom_path = ''"
        "flashrom_path = $flash"
        "eeprom_path = $eeprom"
    ) -join "`n"
    [IO.File]::WriteAllText($config, $toml, (New-Object Text.UTF8Encoding($false)))
    $diskArg = $disk.Replace('\', '/').Replace(',', ',,')
    & $exe -config_path $config -drive "index=0,media=disk,format=qcow2,snapshot=on,file=$diskArg"
    $result = $LASTEXITCODE
} finally {
    Remove-Item -LiteralPath $session -Recurse -Force -ErrorAction SilentlyContinue
}
exit $result
