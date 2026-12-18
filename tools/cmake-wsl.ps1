# Let the Windows CMake Tools extension use the project's existing WSL SDKs.
# cmake-wsl.sh runs in a login shell, so the user's own VITASDK is used.
$ErrorActionPreference = 'Stop'
function ConvertTo-WslPath([string]$Path) {
    [regex]::Replace($Path.Replace('\', '/'), '(?i)([a-z]):/', {
        param($match)
        '/mnt/' + $match.Groups[1].Value.ToLowerInvariant() + '/'
    })
}
$wslArguments = @($args | ForEach-Object { ConvertTo-WslPath $_ })
$script = ConvertTo-WslPath (Join-Path $PSScriptRoot 'cmake-wsl.sh')
& wsl.exe -d archlinux -- bash -l $script @wslArguments
exit $LASTEXITCODE
