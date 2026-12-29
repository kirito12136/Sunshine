# SPDX-License-Identifier: GPL-3.0-only
# Read package metadata without installing the MSI. Smoke-test the extracted ZIP.
param(
    [Parameter(Mandatory)][string]$Directory,
    [Parameter(Mandatory)][ValidateSet('x64', 'Arm64')][string]$Architecture,
    [Parameter(Mandatory)][string]$Version,
    [Parameter(Mandatory)][string]$Commit
)
$ErrorActionPreference = 'Stop'
$msi = @(Get-ChildItem -LiteralPath $Directory -File -Filter '*.msi')
$zip = @(Get-ChildItem -LiteralPath $Directory -File -Filter '*.zip')
if ($msi.Count -ne 1 -or $zip.Count -ne 1) { throw 'Expected one MSI and one ZIP' }

$installer = New-Object -ComObject WindowsInstaller.Installer
$summary = $installer.SummaryInformation($msi[0].FullName, 0)
if (($summary.Property(7) -split ';')[0] -ne $Architecture) { throw 'Incorrect MSI platform' }
$db = $installer.OpenDatabase($msi[0].FullName, 0)
foreach ($property in @{ ProductVersion = $Version; Manufacturer = 'kirito12136' }.GetEnumerator()) {
    $query = 'SELECT `Value` FROM `Property` WHERE `Property` = ''{0}''' -f $property.Key
    $view = $db.OpenView($query)
    $view.Execute()
    $row = $view.Fetch()
    if (!$row -or $row.StringData(1) -cne $property.Value) { throw "Incorrect MSI $($property.Key)" }
    $view.Close()
}

$dest = Join-Path $env:RUNNER_TEMP ([guid]::NewGuid().ToString())
Expand-Archive -LiteralPath $zip[0].FullName -DestinationPath $dest
$binaries = @(Get-ChildItem -Path $dest -Filter sunshine.exe -File -Recurse)
if ($binaries.Count -ne 1) { throw 'Expected a single portable executable' }
$oldPath = $env:Path
Push-Location $binaries[0].DirectoryName
try {
    $env:Path = "$env:SystemRoot\System32;$env:SystemRoot"
    $output = & $binaries[0].FullName --version 2>&1 | Out-String
    Write-Output $output
    $expected = [regex]::Escape("Sunshine version: $Version commit: $Commit")
    if ($LASTEXITCODE -ne 0 -or $output -cnotmatch "$expected(\s|$)") {
        throw 'Incorrect ZIP version or commit'
    }
} finally {
    $env:Path = $oldPath
    Pop-Location
}
