param(
    [string]$IdfProfile,
    [ValidateSet('production', 'lan')]
    [string]$RelayProfile = 'production',
    [string]$RelayEnv,
    [string]$ProvisionFile,
    [string]$BuildDir,
    [string]$FlashPort
)
$ErrorActionPreference = 'Stop'
$projectDir = Split-Path -Parent $PSScriptRoot
if ($IdfProfile) { . $IdfProfile }
if (!$env:IDF_PATH -or !$env:IDF_PYTHON_ENV_PATH) {
    throw 'Activate ESP-IDF v6.1.1, or supply its PowerShell environment script with -IdfProfile.'
}
$python = Join-Path $env:IDF_PYTHON_ENV_PATH 'Scripts/python.exe'
$idf = Join-Path $env:IDF_PATH 'tools/idf.py'
$RelayProfile = $RelayProfile.ToLowerInvariant()
if (!$BuildDir) { $BuildDir = Join-Path $projectDir "build/firmware-$RelayProfile" }
if (!$ProvisionFile) { $ProvisionFile = Join-Path $projectDir '.local/run/provision.json' }
if (!$RelayEnv) { $RelayEnv = Join-Path $projectDir '.local/production/relay.env' }
$options = @('-C', $projectDir, '-B', $BuildDir, "-DANTENNA_RELAY_PROFILE=$RelayProfile",
    "-DANTENNA_PROVISION=$($ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($ProvisionFile))",
    "-DANTENNA_RELAY_ENV=$($ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($RelayEnv))")
if ($FlashPort) { $options += @('-p', $FlashPort, 'flash') }
else { $options += 'build' }
& $python $idf @options
exit $LASTEXITCODE
