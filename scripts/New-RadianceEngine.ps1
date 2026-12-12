<#
.SYNOPSIS
  Packages a Radiance engine folder for the radiance provider and writes its engine.json.
.DESCRIPTION
  An engine folder holds bin\ (radiance_embed.dll and the DLLs it needs) and home\ (kernels and
  architectures). It is never changed after it is made: name it radiance-<version>-<commit> and make
  a new one for every build. The provider refuses a folder whose files do not match engine.json.

  -Template names an existing engine folder whose file list is copied from -BuildBin. Without
  -BuildBin, only engine.json is written for the files already in -Out.
.EXAMPLE
  .\New-RadianceEngine.ps1 -Out F:\stage\radiance-2.9.0-30d271a3 -BuildBin F:\radiance-win\build-win\hip\bin `
      -Template C:\InferDeck\providers\radiance -Version 2.9.0 -BasedOn "Brilliance 0.4.5" -Commit 30d271a3
#>
param(
    [Parameter(Mandatory)][string]$Out,
    [string]$BuildBin,
    [string]$Template,
    [Parameter(Mandatory)][string]$Version,
    [Parameter(Mandatory)][string]$BasedOn,
    [Parameter(Mandatory)][string]$Commit,
    [int]$EmbedAbi = 1
)
$ErrorActionPreference = 'Stop'

if ($BuildBin) {
    if (-not $Template) { throw '-BuildBin needs -Template for the list of files to copy' }
    if (Test-Path $Out) { throw "$Out exists; engine folders are never changed, make a new one" }
    $templateRoot = (Resolve-Path $Template).Path
    foreach ($file in Get-ChildItem $templateRoot -Recurse -File | Where-Object Name -ne 'engine.json') {
        $relative = $file.FullName.Substring($templateRoot.Length + 1)
        $candidates = @((Join-Path $BuildBin $file.Name), (Join-Path $BuildBin ($relative -replace '^home\\', 'radiance_home\')))
        $source = $candidates | Where-Object { Test-Path $_ } | Select-Object -First 1
        if (-not $source) { throw "the build has no $relative (looked for $($candidates -join ', '))" }
        $target = Join-Path $Out $relative
        New-Item -ItemType Directory -Force (Split-Path $target) | Out-Null
        Copy-Item $source $target
    }
}

$root = (Resolve-Path $Out).Path
$files = [ordered]@{}
foreach ($file in Get-ChildItem $root -Recurse -File | Where-Object Name -ne 'engine.json' | Sort-Object FullName) {
    $files[$file.FullName.Substring($root.Length + 1).Replace('\', '/')] = (Get-FileHash $file.FullName -Algorithm SHA256).Hash.ToLowerInvariant()
}
if (-not $files.Contains('bin/radiance_embed.dll')) { throw "$root has no bin\radiance_embed.dll" }
[ordered]@{ name = 'radiance'; version = $Version; based_on = $BasedOn; commit = $Commit; embed_abi = $EmbedAbi; files = $files } |
    ConvertTo-Json -Depth 3 | Set-Content (Join-Path $root 'engine.json') -Encoding utf8NoBOM
"$root\engine.json: $($files.Count) files"
