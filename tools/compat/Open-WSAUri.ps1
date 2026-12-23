# SPDX-License-Identifier: BSD-2-Clause-Patent
[CmdletBinding()]
param([Parameter(Mandatory)][string] $Uri)

$ErrorActionPreference = 'Stop'
$openApp = Join-Path $PSScriptRoot 'Open-WSAApp.ps1'
switch -Regex ($Uri) {
    '^wsa-client://developer-settings/?$' {
        & $openApp -Package com.android.settings -Title 'Developer options (Android)' -SettingsPage Developer
        return
    }
    '^wsa-client://privacy-settings/?$' {
        & $openApp -Package com.android.settings -Title 'Privacy dashboard (Android)' -SettingsPage Privacy
        return
    }
    '^wsa-client://legal-settings/?$' {
        & $openApp -Package com.android.settings -Title 'Android licences' -SettingsPage Legal
        return
    }
    '^wsa-client://app-settings/?\?package=(?<app>[A-Za-z][A-Za-z0-9_]*(?:\.[A-Za-z][A-Za-z0-9_]*)+)$' {
        $package = $Matches.app
        & $openApp -Package $package -Title "App info ($package)" -SettingsPage AppDetails
        return
    }
}
if ($Uri -notmatch '^wsa://(?<target>system|[A-Za-z][A-Za-z0-9_]*(?:\.[A-Za-z][A-Za-z0-9_]*)+)/?$') {
    throw 'Expected a WSA app URI.'
}
$target = $Matches.target
if ($target -eq 'system') {
    & (Join-Path $PSScriptRoot 'Start-WSA.ps1') -Background
    return
}
if ($target -eq 'com.android.documentsui') {
    & $openApp -SystemFiles -Package $target -Title 'Files'
    return
}
$catalog = Join-Path $PSScriptRoot 'AppRuns\SettingsApps.json'
$title = $target
if (Test-Path -LiteralPath $catalog -PathType Leaf) {
    $app = (Get-Content -LiteralPath $catalog -Raw | ConvertFrom-Json).Apps |
        Where-Object PackageName -eq $target | Select-Object -First 1
    if ($app.Title) { $title = $app.Title }
}
& $openApp -Package $target -Title $title
