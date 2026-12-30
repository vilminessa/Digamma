param(
    [Parameter(Mandatory = $true)]
    [string] $Executable,
    [string] $Png2 = 'C:\projs\Digamma\test-data\2.png',
    [string] $Dgm
)

$ErrorActionPreference = 'Stop'
$executablePath = (Resolve-Path -LiteralPath $Executable).Path
$png2Path = (Resolve-Path -LiteralPath $Png2).Path
if ([string]::IsNullOrWhiteSpace($Dgm)) {
    $Dgm = Join-Path (Split-Path -Parent $executablePath) 'dgm.exe'
}
$dgmPath = (Resolve-Path -LiteralPath $Dgm).Path
$approvedTemp = Join-Path $env:LOCALAPPDATA 'Temp\opencode'
New-Item -ItemType Directory -Path $approvedTemp -Force | Out-Null
$work = Join-Path $approvedTemp ("digamma-media-png2-" + [guid]::NewGuid())
New-Item -ItemType Directory -Path $work | Out-Null

function Invoke-And-Compare([string] $InputPng, [string] $Label) {
    $output = Join-Path $work ($Label + '.restored.png')
    $archive = Join-Path $work ($Label + '.v6')
    & $executablePath $InputPng $output $archive
    if ($LASTEXITCODE -ne 0) {
        throw "slow codec executable failed for $Label (exit $LASTEXITCODE)"
    }
    & $dgmPath t $archive
    if ($LASTEXITCODE -ne 0) {
        throw "dgm t failed for $Label (exit $LASTEXITCODE)"
    }
    $sourceHash = (Get-FileHash -LiteralPath $InputPng -Algorithm SHA256).Hash
    $outputHash = (Get-FileHash -LiteralPath $output -Algorithm SHA256).Hash
    if ($sourceHash -ne $outputHash) {
        throw "SHA256 mismatch for ${Label}: $sourceHash != $outputHash"
    }
    Write-Host "$Label exact-byte SHA256: $sourceHash"
    Remove-Item -LiteralPath $output -Force
    Remove-Item -LiteralPath $archive -Force
}

try {
    Invoke-And-Compare $png2Path 'PNG2'
}
finally {
    Remove-Item -LiteralPath $work -Recurse -Force -ErrorAction SilentlyContinue
}
