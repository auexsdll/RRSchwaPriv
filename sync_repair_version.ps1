# sync_repair_version.ps1
# repair.manifest'in assemblyIdentity versiyonunu schwa_version.h'daki
# SCHWA_VERSION'dan otomatik olarak senkronize eder.
# Tek versiyon kaynagi: schwa_version.h

$ErrorActionPreference = "Stop"

$content = Get-Content "schwa_version.h" -Raw
if ($content -match 'L"(\d+)\.(\d+)\.(\d+)"') {
    $ver4 = "$($matches[1]).$($matches[2]).$($matches[3]).0"
    $manifest = Get-Content "repair.manifest" -Raw
    $manifest = [regex]::Replace($manifest, '(<assemblyIdentity[^>]*version=")[\d.]+(")', '${1}' + $ver4 + '${2}')
    Set-Content "repair.manifest" $manifest
    Write-Host "[version] repair.manifest senkronize edildi: $ver4"
}
else {
    Write-Error "[version] schwa_version.h'dan SCHWA_VERSION parse edilemedi."
    exit 1
}
