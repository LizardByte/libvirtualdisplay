<#
.SYNOPSIS
  Check the CPack ZIP against the signed driver package and the Release build.
#>
param(
  [Parameter(Mandatory)] [string] $PackagePath,
  [Parameter(Mandatory)] [string] $DriverPackage,
  [Parameter(Mandatory)] [string] $ToolDirectory
)

$ErrorActionPreference = 'Stop'
$package = Get-Item -LiteralPath $PackagePath
$source = Split-Path -Parent $PSScriptRoot

# CPack installs the DLL from the build target. Compare it with the separate
# copy used by Inf2Cat to generate the catalog.
$files = @{
  'LICENSE' = "$source/LICENSE"
  'README.md' = "$source/README.md"
  'driver/LizardByteVirtualDisplay.cat' = "$DriverPackage/lizardbytevirtualdisplay.cat"
  'driver/LizardByteVirtualDisplay.cer' = "$DriverPackage/LizardByteVirtualDisplay.cer"
  'driver/LizardByteVirtualDisplay.dll' = "$DriverPackage/LizardByteVirtualDisplay.dll"
  'driver/LizardByteVirtualDisplay.inf' = "$DriverPackage/LizardByteVirtualDisplay.inf"
  'tools/virtualdisplay.exe' = "$ToolDirectory/virtualdisplay.exe"
  'tools/virtualdisplay_broker.exe' = "$ToolDirectory/virtualdisplay_broker.exe"
  'tools/virtualdisplay_probe.exe' = "$ToolDirectory/virtualdisplay_probe.exe"
  'vulkan-layer/VkLayer_lizardbyte_hdr.dll' = "$ToolDirectory/VkLayer_lizardbyte_hdr.dll"
  'vulkan-layer/VkLayer_lizardbyte_hdr.json' = "$source/src/driver/vulkan_layer/VkLayer_lizardbyte_hdr.json"
}

$prefix = "$($package.BaseName)/"
$expected = @('driver/', 'tools/', 'vulkan-layer/') + $files.Keys
$archive = [IO.Compression.ZipFile]::OpenRead($package.FullName)
try {
  $names = $expected | ForEach-Object { "$prefix$_" }
  if (Compare-Object -ReferenceObject $names -DifferenceObject $archive.Entries.FullName -CaseSensitive) {
    throw 'The Windows package differs from the expected release file list.'
  }

  foreach ($path in $files.Keys) {
    $entry = $archive.GetEntry("$prefix$path")
    if ($entry.Length -eq 0) {
      throw "Empty Windows package file: $path"
    }
    $stream = $entry.Open()
    try {
      $actual = Get-FileHash -InputStream $stream -Algorithm SHA256
    } finally {
      $stream.Dispose()
    }
    $original = Get-FileHash -LiteralPath $files[$path] -Algorithm SHA256
    if ($actual.Hash -ne $original.Hash) {
      throw "Windows package file differs from its build input: $path"
    }
  }
} finally {
  $archive.Dispose()
}
