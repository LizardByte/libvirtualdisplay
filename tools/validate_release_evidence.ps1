param(
  [string] $EvidenceJson,
  [string] $EvidencePath,
  [string] $ExpectedTag,
  [string] $ExpectedCommit,
  [string] $PackagePath
)

$ErrorActionPreference = 'Stop'

function Read-EvidenceText([string] $Json, [string] $Path) {
  if (-not [string]::IsNullOrWhiteSpace($Json)) {
    return $Json
  }

  if (-not [string]::IsNullOrWhiteSpace($Path)) {
    if (-not (Test-Path -LiteralPath $Path)) {
      throw "Release evidence file not found: $Path"
    }
    return Get-Content -LiteralPath $Path -Raw
  }

  throw 'Release evidence JSON is required before publishing a production package.'
}

function Get-RequiredValue($Object, [string] $Name) {
  $value = $Object.$Name
  if ($null -eq $value -or ([string] $value).Trim().Length -eq 0) {
    throw "Release evidence is missing '$Name'."
  }
  return $value
}

function Assert-TrueEvidenceField($Object, [string] $Name) {
  $property = $Object.PSObject.Properties[$Name]
  if ($null -eq $property) {
    throw "Release evidence is missing '$Name'."
  }

  $value = $property.Value
  if ($value -isnot [bool] -or $value -ne $true) {
    throw "Release evidence '$Name' must be JSON boolean true."
  }
}

$evidence = Read-EvidenceText -Json $EvidenceJson -Path $EvidencePath | ConvertFrom-Json

$commitSha = Get-RequiredValue $evidence 'commit_sha'
$tag = Get-RequiredValue $evidence 'tag'
if (-not [string]::IsNullOrWhiteSpace($ExpectedTag) -and $tag -ne $ExpectedTag) {
  throw "Release evidence tag '$tag' does not match expected tag '$ExpectedTag'."
}
if (-not [string]::IsNullOrWhiteSpace($ExpectedCommit) -and $commitSha.ToLowerInvariant() -ne $ExpectedCommit.ToLowerInvariant()) {
  throw "Release evidence commit '$commitSha' does not match expected commit '$ExpectedCommit'."
}
Get-RequiredValue $evidence 'windows_sdk_version' | Out-Null
Get-RequiredValue $evidence 'wdk_version' | Out-Null
Get-RequiredValue $evidence 'driver_package' | Out-Null
Get-RequiredValue $evidence 'tool_package' | Out-Null

$signing = Get-RequiredValue $evidence 'signing'
if ($signing.channel -ne 'HLK/WHQL') {
  throw "Production release signing channel must be HLK/WHQL."
}
Get-RequiredValue $signing 'submission_id' | Out-Null
Get-RequiredValue $signing 'catalog_result' | Out-Null

$requiredHlkTests = @(
  'Indirect Display Inactive Path',
  'Indirect Display Mode Change',
  'Indirect Display PnP Stop-Start Indirect Display Adapter',
  'Indirect Display PnP Stop-Start Render Adapter',
  'Indirect Display Render Adapter TDR'
)

$hlk = Get-RequiredValue $evidence 'hlk'
Get-RequiredValue $hlk 'project' | Out-Null
foreach ($testName in $requiredHlkTests) {
  $testResults = @($hlk.tests | Where-Object { $_.name -eq $testName })
  if ($testResults.Count -ne 1) {
    throw "HLK evidence must contain exactly one '$testName' result; found $($testResults.Count)."
  }

  $entry = $testResults[0]
  $waiver = $entry.PSObject.Properties['waiver_accepted']
  $waiverAccepted = $null -ne $waiver -and $waiver.Value -is [bool] -and $waiver.Value
  if ($entry.status -ne 'passed' -and -not $waiverAccepted) {
    throw "HLK test '$testName' must pass or have an accepted JSON boolean waiver."
  }
}

Assert-TrueEvidenceField $evidence 'hvci_readiness_passed'
Assert-TrueEvidenceField $evidence 'memory_integrity_functional_passed'
Assert-TrueEvidenceField $evidence 'fresh_install_passed'
Assert-TrueEvidenceField $evidence 'upgrade_install_passed'
Assert-TrueEvidenceField $evidence 'permanent_identity_retention_passed'
Assert-TrueEvidenceField $evidence 'temporary_cleanup_passed'

if (-not [string]::IsNullOrWhiteSpace($PackagePath)) {
  $packages = @(Get-ChildItem -Path $PackagePath -File)
  if ($packages.Count -ne 1) {
    throw "Expected exactly one release package for '$PackagePath', found $($packages.Count)."
  }
  $expectedPackageHash = Get-RequiredValue $evidence 'package_sha256'
  $actualPackageHash = (Get-FileHash -LiteralPath $packages[0].FullName -Algorithm SHA256).Hash.ToLowerInvariant()
  if ($actualPackageHash -ne $expectedPackageHash.ToLowerInvariant()) {
    throw "Release package SHA256 '$actualPackageHash' does not match evidence '$expectedPackageHash'."
  }
}

Write-Information 'Release evidence gate passed.' -InformationAction Continue
