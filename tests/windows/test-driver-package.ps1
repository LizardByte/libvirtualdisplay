# Exercise the ZIP verifier without a WDK, a signing key or an installed driver.
$ErrorActionPreference = 'Stop'
$source = (Get-Item -LiteralPath "$PSScriptRoot/../..").FullName
$verify = Join-Path $source 'tools/verify_windows_package.ps1'
$fixture = New-Item -ItemType Directory -Path (Join-Path ([IO.Path]::GetTempPath()) ([IO.Path]::GetRandomFileName()))
$package = Join-Path $fixture.FullName 'fixture.zip'
$inputs = @{
  PackagePath = $package
  DriverPackage = $fixture.FullName
  ToolDirectory = $fixture.FullName
}

function Assert-PackageRejected([string] $Reason) {
  # An unrelated exception must not turn a failed test into a pass.
  try {
    & $verify @inputs
  } catch {
    if (-not $_.Exception.Message.Contains($Reason)) {
      throw
    }
    return
  }
  throw "Expected package rejection: $Reason"
}

try {
  $archive = [IO.Compression.ZipFile]::Open($package, 'Create')
  try {
    foreach ($directory in 'driver', 'tools', 'vulkan-layer') {
      $null = $archive.CreateEntry("fixture/$directory/")
    }
    foreach ($file in 'LICENSE', 'README.md') {
      $null = [IO.Compression.ZipFileExtensions]::CreateEntryFromFile($archive, "$source/$file", "fixture/$file")
    }
    $manifest = 'VkLayer_lizardbyte_hdr.json'
    $null = [IO.Compression.ZipFileExtensions]::CreateEntryFromFile(
      $archive, "$source/src/driver/vulkan_layer/$manifest", "fixture/vulkan-layer/$manifest")

    $binaries = @(
      'driver/LizardByteVirtualDisplay.cat'
      'driver/LizardByteVirtualDisplay.cer'
      'driver/LizardByteVirtualDisplay.dll'
      'driver/LizardByteVirtualDisplay.inf'
      'tools/virtualdisplay.exe'
      'tools/virtualdisplay_broker.exe'
      'tools/virtualdisplay_probe.exe'
      'vulkan-layer/VkLayer_lizardbyte_hdr.dll'
    )
    foreach ($path in $binaries) {
      $file = Join-Path $fixture.FullName (Split-Path -Leaf $path)
      [IO.File]::WriteAllText($file, $path)
      $null = [IO.Compression.ZipFileExtensions]::CreateEntryFromFile($archive, $file, "fixture/$path")
    }
  } finally {
    $archive.Dispose()
  }

  & $verify @inputs
  # A stale archive still has every expected name and the same file lengths.
  foreach ($path in $binaries) {
    $file = Join-Path $fixture.FullName (Split-Path -Leaf $path)
    [IO.File]::WriteAllText($file, "X$($path.Substring(1))")
    Assert-PackageRejected "differs from its build input: $path"
    [IO.File]::WriteAllText($file, $path)
  }

  $dll = 'fixture/driver/LizardByteVirtualDisplay.dll'
  foreach ($case in 'empty', 'duplicate') {
    $archive = [IO.Compression.ZipFile]::Open($package, 'Update')
    try {
      if ($case -eq 'empty') {
        $archive.GetEntry($dll).Delete()
      }
      $null = $archive.CreateEntry($dll)
    } finally {
      $archive.Dispose()
    }
    if ($case -eq 'empty') {
      Assert-PackageRejected 'Empty Windows package file: driver/LizardByteVirtualDisplay.dll'
    } else {
      Assert-PackageRejected 'expected release file list'
    }
  }
} finally {
  $fixture.Delete($true)
}
