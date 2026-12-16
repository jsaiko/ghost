# SPDX-FileCopyrightText: 2026 Joseph Saiko <https://saiko.dev>
# SPDX-License-Identifier: GPL-3.0-only

<#
.SYNOPSIS
Packages ghost-idd for testing: catalog, test signature, and (with
-Install) the driver store.

.DESCRIPTION
Takes ghost-idd.dll and ghost-idd.inf from the build's bin directory, stamps
-Version into the INF, makes the catalog with the WDK's Inf2Cat, and signs
both with a self-signed code-signing certificate ("ghost test driver
signing", made in CurrentUser\My the first time). -Install then adds the
package to the driver store with pnputil (elevated).

Windows takes a user-mode driver signed by a publisher it trusts, with no
test-signing mode: -TrustCertificate adds the certificate to the machine's
Root and TrustedPublisher stores, once, which makes this machine trust
anything signed with it. For testing only.

.EXAMPLE
host\shade\tools\idd-package.ps1 -Build build-shade -Version 0.1.0.4 -TrustCertificate -Install
#>
param(
    [string]$Build = 'build-shade',
    [Parameter(Mandatory)][string]$Version,
    [switch]$TrustCertificate,
    [switch]$Install
)
$ErrorActionPreference = 'Stop'
$bin = Join-Path $Build 'bin'
$pkg = Join-Path $Build 'idd-package'
$inf2cat = Get-ChildItem (Join-Path $Build 'packages\wdk.x64\c\bin') -Recurse -Filter Inf2Cat.exe | Select-Object -First 1
if (-not $inf2cat) { throw "no Inf2Cat under $Build\packages (configure with CMake first: it fetches the WDK)" }

New-Item -ItemType Directory -Force $pkg | Out-Null
Remove-Item (Join-Path $pkg 'ghost-idd.cat') -ErrorAction SilentlyContinue
Copy-Item (Join-Path $bin 'ghost-idd.dll') $pkg -Force
$date = Get-Date -Format 'MM/dd/yyyy'
(Get-Content (Join-Path $bin 'ghost-idd.inf')) -replace '^DriverVer\s*=.*', "DriverVer   = $date,$Version" |
    Set-Content (Join-Path $pkg 'ghost-idd.inf') -Encoding ascii
& $inf2cat.FullName "/driver:$((Resolve-Path $pkg).Path)" /os:ServerFE_X64,10_X64 | Out-Null
if ($LASTEXITCODE) { throw 'Inf2Cat failed' }

$subject = 'CN=ghost test driver signing'
$cert = Get-ChildItem Cert:\CurrentUser\My -CodeSigningCert | Where-Object Subject -eq $subject | Select-Object -First 1
if (-not $cert) {
    $cert = New-SelfSignedCertificate -Subject $subject -Type CodeSigningCert -CertStoreLocation Cert:\CurrentUser\My `
        -KeyAlgorithm RSA -KeyLength 3072 -HashAlgorithm SHA256 -NotAfter (Get-Date).AddYears(3)
}
foreach ($f in 'ghost-idd.dll', 'ghost-idd.cat') {
    $null = Set-AuthenticodeSignature (Join-Path $pkg $f) -Certificate $cert -HashAlgorithm SHA256
}
$cer = Join-Path $pkg 'ghost-test-signing.cer'
Export-Certificate -Cert $cert -FilePath $cer | Out-Null
Write-Host "signed $pkg with $($cert.Thumbprint)"

if ($TrustCertificate) {
    foreach ($store in 'Root', 'TrustedPublisher') {
        $null = Import-Certificate -FilePath $cer -CertStoreLocation "Cert:\LocalMachine\$store"
    }
    Write-Host 'this machine now trusts the test certificate (Root, TrustedPublisher)'
}
if ($Install) {
    pnputil /add-driver (Join-Path $pkg 'ghost-idd.inf') /install
    if ($LASTEXITCODE) { throw 'pnputil failed' }
}
