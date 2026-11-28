# SPDX-License-Identifier: GPL-2.0-or-later
param(
    [ValidateSet('Stable', 'Preview')][string]$Channel,
    [ValidateSet('Menu', 'Launch', 'Update', 'Rollback', 'Resume')]
    [string]$Action = 'Menu',
    [string]$Iso
)
$ErrorActionPreference = 'Stop'
$ProgressPreference = 'SilentlyContinue'
[Net.ServicePointManager]::SecurityProtocol = [Net.SecurityProtocolType]::Tls12
$repo = 'Rabiehw1/Original-Xbox'
$api = "https://api.github.com/repos/$repo/releases"
$root = Join-Path $env:LOCALAPPDATA 'CopperMineLauncher'
$settings = Join-Path $root 'coppermine.toml'
$statePath = Join-Path $root 'state.json'
$arch = if ($env:PROCESSOR_ARCHITEW6432) {
    $env:PROCESSOR_ARCHITEW6432
} else {
    $env:PROCESSOR_ARCHITECTURE
}
$package = switch ($arch) {
    'AMD64' { 'windows-x86_64' }
    'ARM64' { 'windows-arm64' }
    default { throw "Unsupported Windows architecture: $arch" }
}
[void][IO.Directory]::CreateDirectory($root)

function Write-Atomic($Path, [string]$Contents) {
    $tmp = "$Path.new"
    [IO.File]::WriteAllText($tmp, $Contents, [Text.UTF8Encoding]::new($false))
    if ([IO.File]::Exists($Path)) {
        [IO.File]::Replace($tmp, $Path, "$Path.old")
        Remove-Item -LiteralPath "$Path.old" -Force -ErrorAction SilentlyContinue
    } else {
        [IO.File]::Move($tmp, $Path)
    }
}

function Save-State {
    Write-Atomic $statePath ($state | ConvertTo-Json -Depth 6)
}

function Get-Release($Name) {
    if ($Name -eq 'Stable') {
        return Invoke-RestMethod -Uri "$api/latest" -TimeoutSec 20
    }
    $releases = Invoke-RestMethod -Uri "${api}?per_page=100" -TimeoutSec 20
    $release = $releases | Where-Object {
        $_.prerelease -and -not $_.draft -and $_.tag_name -match '^preview-[0-9]+-[0-9]+$'
    } | Sort-Object {
        $parts = $_.tag_name.Split('-')
        [version]("$($parts[1]).$($parts[2])")
    } -Descending | Select-Object -First 1
    if (!$release) { throw 'No CopperMine Preview has been published yet.' }
    return $release
}

function Receive-Asset($Asset, $Tag, $Destination) {
    if (!$Asset -or $Asset.name -notmatch '^[a-zA-Z0-9_.-]+$' -or
        $Asset.sha256 -notmatch '^[0-9a-fA-F]{64}$' -or $Asset.size -le 0) {
        throw 'Invalid release asset metadata.'
    }
    $url = "https://github.com/$repo/releases/download/$Tag/$($Asset.name)"
    if ($Asset.url -cne $url) { throw 'The asset URL does not match this release.' }
    Invoke-WebRequest -Uri $url -OutFile $Destination -UseBasicParsing -TimeoutSec 180
    if ((Get-Item -LiteralPath $Destination).Length -ne $Asset.size -or
        (Get-FileHash -LiteralPath $Destination -Algorithm SHA256).Hash -ine $Asset.sha256) {
        throw "Verification failed for $($Asset.name)."
    }
}

function Update-Channel($Name, $Track) {
    $release = Get-Release $Name
    $tag = $release.tag_name
    if (($Name -eq 'Stable' -and ($release.prerelease -or $tag -notmatch '^v[0-9]+\.[0-9]+\.[0-9]+$')) -or
        ($Name -eq 'Preview' -and $tag -notmatch '^preview-[0-9]+-[0-9]+$')) {
        throw 'Unexpected release tag.'
    }
    if ($Track.current -and $Track.current.tag -eq $tag) { return }

    $base = "https://github.com/$repo/releases/download/$tag"
    $manifest = Invoke-RestMethod -Uri "$base/manifest.json" -TimeoutSec 20
    if ($manifest.schema -ne 1 -or $manifest.tag -cne $tag -or
        $manifest.commit -notmatch '^[0-9a-f]{40}$') {
        throw 'The manifest does not match the release.'
    }
    $windows = $manifest.assets.PSObject.Properties[$package].Value
    $firmware = $manifest.assets.firmware
    if ($windows.name -notlike '*.zip' -or $firmware.name -notlike '*.bin') {
        throw 'The release is missing a Windows package or firmware.'
    }

    $id = [guid]::NewGuid().ToString('N')
    $stage = Join-Path $root "stage-$id"
    $install = Join-Path $root "install-$id"
    [void][IO.Directory]::CreateDirectory($stage)
    try {
        Write-Host "Downloading $Name $tag..."
        $zip = Join-Path $stage 'emulator.zip'
        $bios = Join-Path $stage 'firmware.bin'
        Receive-Asset $windows $tag $zip
        Receive-Asset $firmware $tag $bios
        $payload = Join-Path $stage 'payload'
        Expand-Archive -LiteralPath $zip -DestinationPath $payload
        if (!(Test-Path -LiteralPath (Join-Path $payload 'coppermine.exe') -PathType Leaf)) {
            throw 'The verified archive is missing coppermine.exe.'
        }
        Move-Item -LiteralPath $bios -Destination (Join-Path $payload 'launcher-firmware.bin')
        [IO.Directory]::Move($payload, $install)
        $discard = $Track.previous
        $prior = $Track.current
        $Track.previous = $prior
        $Track.current = [pscustomobject]@{ tag = $tag; id = $id }
        try {
            Save-State
        } catch {
            $Track.current = $prior
            $Track.previous = $discard
            Remove-Item -LiteralPath $install -Recurse -Force -ErrorAction SilentlyContinue
            throw
        }
        if ($discard -and $discard.id -match '^[0-9a-f]{32}$') {
            Remove-Item -LiteralPath (Join-Path $root "install-$($discard.id)") -Recurse -Force -ErrorAction SilentlyContinue
        }
        Write-Host "Installed $Name $tag."
    } finally {
        Remove-Item -LiteralPath $stage -Recurse -Force -ErrorAction SilentlyContinue
    }
}

function Set-TomlValue([string[]]$Lines, [string]$Section, [string]$Key, [string]$Value) {
    $output = [Collections.Generic.List[string]]::new()
    $inSection = $false
    $foundSection = $false
    $written = $false
    foreach ($line in $Lines) {
        if ($line -match '^\s*\[([^\[\]]+)\]\s*(?:#.*)?$') {
            if ($inSection -and !$written) {
                $output.Add("$Key = $Value")
                $written = $true
            }
            $inSection = $Matches[1] -ceq $Section
            $foundSection = $foundSection -or $inSection
        }
        if ($inSection -and $line -match ('^\s*' + [regex]::Escape($Key) + '\s*=')) {
            if (!$written) { $output.Add("$Key = $Value"); $written = $true }
        } else {
            $output.Add($line)
        }
    }
    if (!$foundSection) { $output.Add("[$Section]") }
    if (!$written) { $output.Add("$Key = $Value") }
    $output.ToArray()
}

function Start-CopperMine($Track) {
    if (!$Track.current -or $Track.current.id -notmatch '^[0-9a-f]{32}$') {
        throw 'No CopperMine build is installed for this channel.'
    }
    $folder = Join-Path $root "install-$($Track.current.id)"
    $exe = Join-Path $folder 'coppermine.exe'
    $bios = Join-Path $folder 'launcher-firmware.bin'
    if (!(Test-Path -LiteralPath $exe -PathType Leaf) -or
        !(Test-Path -LiteralPath $bios -PathType Leaf)) {
        throw 'The installed build is incomplete.'
    }
    $lines = if (Test-Path -LiteralPath $settings) { [IO.File]::ReadAllLines($settings) }
    if ($null -eq $lines) { $lines = @() }
    $lines = Set-TomlValue $lines 'general' 'show_welcome' 'false'
    $lines = Set-TomlValue $lines 'general.updates' 'check' 'false'
    $lines = Set-TomlValue $lines 'sys.files' 'bootrom_path' "''"
    $lines = Set-TomlValue $lines 'sys.files' 'flashrom_path' (ConvertTo-Json -InputObject $bios -Compress)
    if ($script:Iso) {
        $disc = Get-Item -LiteralPath $script:Iso
        if ($disc.PSIsContainer -or $disc.Extension -ine '.iso') { throw 'Select an ISO file.' }
        $lines = Set-TomlValue $lines 'sys.files' 'dvd_path' (ConvertTo-Json -InputObject $disc.FullName -Compress)
    }
    Write-Atomic $settings (($lines -join "`n") + "`n")
    $process = Start-Process -FilePath $exe -ArgumentList "-config_path `"$settings`"" `
        -WorkingDirectory $root -Wait -PassThru
    if ($process.ExitCode) { throw "CopperMine exited with code $($process.ExitCode)." }
}

$lock = [IO.File]::Open((Join-Path $root 'launcher.lock'), 'OpenOrCreate', 'ReadWrite', 'None')
try {
    $state = if (Test-Path -LiteralPath $statePath) {
        Get-Content -LiteralPath $statePath -Raw | ConvertFrom-Json
    } else {
        '{"channel":"Stable","Stable":{"current":null,"previous":null,"paused":false},"Preview":{"current":null,"previous":null,"paused":false}}' | ConvertFrom-Json
    }
    if (!$Channel) { $Channel = $state.channel }
    if ($Action -eq 'Menu') {
        Write-Host "CopperMine Launcher ($Channel)"
        Write-Host '[1] Play  [2] Choose ISO and play  [3] Switch channel'
        Write-Host '[4] Roll back  [5] Resume updates  [Enter] Exit'
        switch (Read-Host 'Select') {
            '1' { $Action = 'Launch' }
            '2' {
                Add-Type -AssemblyName System.Windows.Forms
                $picker = [Windows.Forms.OpenFileDialog]::new()
                try {
                    $picker.Filter = 'Xbox disc images (*.iso)|*.iso'
                    if ($picker.ShowDialog() -ne 'OK') { return }
                    $Iso = $picker.FileName
                } finally { $picker.Dispose() }
                $Action = 'Launch'
            }
            '3' {
                $Channel = if ($Channel -eq 'Stable') { 'Preview' } else { 'Stable' }
                $state.channel = $Channel
                Save-State
                Write-Host "Switched to $Channel."
                $Action = 'Launch'
            }
            '4' { $Action = 'Rollback' }
            '5' { $Action = 'Resume' }
            default { return }
        }
    }
    $track = $state.$Channel
    switch ($Action) {
        'Rollback' {
            if (!$track.previous) { throw 'There is no earlier installed build for this channel.' }
            $rolledBack = $track.previous
            $track.previous = $track.current
            $track.current = $rolledBack
            $track.paused = $true
            Save-State
            Write-Host "Rolled back to $($track.current.tag). Automatic updates are paused for $Channel."
        }
        'Resume' {
            $track.paused = $false
            Save-State
            Update-Channel $Channel $track
        }
        'Update' {
            if ($track.paused) { throw 'Updates are paused. Select Resume updates first.' }
            Update-Channel $Channel $track
        }
        'Launch' {
            if (!$track.paused) {
                try { Update-Channel $Channel $track }
                catch {
                    if (!$track.current) { throw }
                    Write-Warning "Update failed. Starting the installed build. $_"
                }
            }
            Start-CopperMine $track
        }
    }
} finally {
    $lock.Dispose()
}
