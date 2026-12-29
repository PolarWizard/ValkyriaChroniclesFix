<#
MIT License

Copyright (c) 2024 Dominik Protasewicz

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in all
copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
SOFTWARE.
#>

# Puts the 32-bit d3d9.dll of DXVK's official release into a folder: .\dxvk.ps1 <folder>
# Older 3.x versions freeze RTX 50 cards. Test a new version on one before changing this.
$version = "3.2.1"
$hash = "18798917339c189a6b310f7f72a52fb85bbffc3b2c947b7934b5d271e522405c"

$ErrorActionPreference = "Stop"
$ProgressPreference = "SilentlyContinue"

New-Item -Path "$PSScriptRoot\build", $args[0] -ItemType Directory -Force | Out-Null
$tar = "$PSScriptRoot\build\dxvk-$version.tar.gz"
if (-not (Test-Path $tar) -or (Get-FileHash $tar -Algorithm SHA256).Hash -ne $hash) {
    Invoke-WebRequest -UseBasicParsing -Uri "https://github.com/doitsujin/dxvk/releases/download/v$version/dxvk-$version.tar.gz" -OutFile $tar
    if ((Get-FileHash $tar -Algorithm SHA256).Hash -ne $hash) { throw "$tar has the wrong hash" }
}
# Not the tar of Git, which takes C: for the name of a computer.
& "$env:SystemRoot\System32\tar.exe" -xzf $tar --strip-components=2 -C $args[0] "dxvk-$version/x32/d3d9.dll"
if ($LASTEXITCODE -ne 0) { throw "Could not extract $tar" }
