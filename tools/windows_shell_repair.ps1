$ErrorActionPreference = 'Stop'
$packages = @(
    'MicrosoftWindows.Client.CBS_cw5n1h2txyewy',
    'Microsoft.UI.Xaml.CBS_8wekyb3d8bbwe',
    'MicrosoftWindows.Client.Core_cw5n1h2txyewy'
)

# Microsoft KB5072911 documents registering these XAML dependencies in the
# affected user's session, then restarting the shell infrastructure.
foreach ($package in $packages) {
    $name = $package.Substring(0, $package.LastIndexOf('_'))
    $manifest = Join-Path $env:SystemRoot "SystemApps\$package\AppxManifest.xml"
    if ((Test-Path -LiteralPath $manifest) -and
        -not (Get-AppxPackage -Name $name -ErrorAction Stop)) {
        Add-AppxPackage -Register -Path $manifest -DisableDevelopmentMode
        Write-Host "Registered $name"
    }
}
Write-Host 'Save work and finish any file copies before restarting the desktop.'
if ((Read-Host 'Restart Explorer and the shell infrastructure? [Y/N]') -ne 'Y') { exit }
$session = (Get-Process -Id $PID).SessionId
Get-Process -Name explorer,sihost -ErrorAction SilentlyContinue |
    Where-Object SessionId -eq $session | Stop-Process -Force -ErrorAction Continue
Start-Process (Join-Path $env:SystemRoot 'explorer.exe')
