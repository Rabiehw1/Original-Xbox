# SPDX-License-Identifier: GPL-2.0-or-later
$ErrorActionPreference = 'Stop'

$exe = Join-Path $PSScriptRoot 'coppermine.exe'
$bios = Join-Path $PSScriptRoot 'storage-bios.bin'
$disk = Join-Path $PSScriptRoot 'storage-fixture.qcow2'
foreach ($file in @($exe, $bios, $disk)) {
    if (-not (Test-Path -LiteralPath $file -PathType Leaf)) {
        throw "Missing $file. Extract the full CopperMine Windows demo package."
    }
}

$data = Join-Path $env:LOCALAPPDATA 'CopperMine\StorageDemo'
[void][IO.Directory]::CreateDirectory($data)
$lock = [IO.File]::Open((Join-Path $data 'launcher.lock'), 'OpenOrCreate', 'Write', 'None')
try {
    do {
        # Keep open guest files outside the installation directory so the
        # inherited updater can replace the packaged files while CopperMine runs.
        $session = Join-Path $data ([guid]::NewGuid().ToString('N'))
        [void][IO.Directory]::CreateDirectory($session)
        try {
            Copy-Item -LiteralPath $bios -Destination (Join-Path $session 'bios.bin')
            Copy-Item -LiteralPath $disk -Destination (Join-Path $session 'disk.qcow2')
            $config = Join-Path $session 'demo.toml'
            $flash = (Join-Path $session 'bios.bin').Replace('\', '/') | ConvertTo-Json -Compress
            $eeprom = (Join-Path $data 'eeprom.bin').Replace('\', '/') | ConvertTo-Json -Compress
            $toml = @(
                '[general]'
                'show_welcome = false'
                ''
                '[sys.files]'
                "bootrom_path = ''"
                "flashrom_path = $flash"
                "eeprom_path = $eeprom"
            ) -join "`n"
            [IO.File]::WriteAllText($config, $toml, (New-Object Text.UTF8Encoding($false)))
            $diskArg = (Join-Path $session 'disk.qcow2').Replace('\', '/').Replace(',', ',,')
            $env:COPPERMINE_UPDATE_CHANNEL = 'preview'
            & $exe -config_path $config -device lpc47m157 -serial stdio -drive "index=0,media=disk,format=qcow2,snapshot=on,file=$diskArg"
            $result = $LASTEXITCODE
        } finally {
            Remove-Item -LiteralPath $session -Recurse -Force -ErrorAction SilentlyContinue
        }
        # The inherited updater requests a restart after unpacking a preview.
    } while ($result -eq 42)
} finally {
    $lock.Dispose()
}
exit $result
