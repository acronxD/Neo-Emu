param(
    # Change this ONE line to your GitHub "owner/repo" before publishing online releases:
    [string]$GitHubRepo = 'acronxD/Neo-Emu',
    # Use 'latest' to always fetch the newest GitHub Release, or a specific tag like 'v3.1.0':
    [string]$ReleaseTag = 'latest',
    # Pass -WebOnly to skip building the ~1.3 GB offline all-in-one EXE:
    [switch]$WebOnly
)

$ErrorActionPreference = 'Stop'

$version   = '3.1.0'
$root      = 'C:\Users\acron\Desktop\MAIN-emuT1'
$instRoot  = Join-Path $root 'Installer'
$outDir    = Join-Path $instRoot 'out'
$relDir    = Join-Path $root 'Release'
$ghDir     = Join-Path $relDir 'github_release'
New-Item -ItemType Directory -Force -Path $outDir, $relDir, $ghDir | Out-Null

Write-Host '=== [1/5] Building NEO RK.14 Launcher (NeoKernel.exe) ==='
dotnet publish (Join-Path $instRoot 'NeoKernelLauncher\NeoKernelLauncher.csproj') -c Release -o (Join-Path $outDir 'launcher')
if ($LASTEXITCODE -ne 0) { throw 'NeoKernelLauncher publish failed' }

Write-Host "=== [2/5] Building NEO RK.14 Setup UI (GitHub: $GitHubRepo @ $ReleaseTag) ==="
dotnet publish (Join-Path $instRoot 'NeoKernelSetupUI\NeoKernelSetupUI.csproj') -c Release `
    -p:GitHubRepo="$GitHubRepo" -p:ReleaseTag="$ReleaseTag" `
    -o (Join-Path $outDir 'setupui')
if ($LASTEXITCODE -ne 0) { throw 'NeoKernelSetupUI publish failed' }

$setupUiExe = Join-Path $outDir 'setupui\SetupUI.exe'
$webSetupExe = Join-Path $relDir 'NEO_RK14_WebSetup.exe'
Copy-Item -Force $setupUiExe $webSetupExe

Write-Host '=== [3/5] Packing Payload.zip ==='
$payloadZip = Join-Path $outDir 'Payload.zip'
if (Test-Path $payloadZip) { Remove-Item -Force $payloadZip }

Add-Type -AssemblyName System.IO.Compression
Add-Type -AssemblyName System.IO.Compression.FileSystem

$zipStream = [System.IO.File]::Create($payloadZip)
$zip = New-Object System.IO.Compression.ZipArchive($zipStream, [System.IO.Compression.ZipArchiveMode]::Create)

function Add-FileToZip($archive, [string]$srcFile, [string]$entryName) {
    $norm = $entryName.Replace('\', '/')
    [System.IO.Compression.ZipFileExtensions]::CreateEntryFromFile($archive, $srcFile, $norm, [System.IO.Compression.CompressionLevel]::Optimal) | Out-Null
}

function Add-DirToZip($archive, [string]$srcDir, [string]$entryPrefix, [scriptblock]$filter = $null, [scriptblock]$rename = $null) {
    $baseLen = $srcDir.TrimEnd('\').Length + 1
    foreach ($f in Get-ChildItem -Path $srcDir -Recurse -File) {
        if ($filter -and -not (& $filter $f)) { continue }
        $rel = $f.FullName.Substring($baseLen).Replace('\', '/')
        if ($rename) { $rel = & $rename $rel $f }
        Add-FileToZip $archive $f.FullName "$entryPrefix/$rel"
    }
}

# Launcher + Brand Logo & Default Wallpaper Assets + KernelSU Manager APK
Add-FileToZip $zip (Join-Path $outDir 'launcher\NeoKernel.exe') 'NeoKernel.exe'
Add-FileToZip $zip (Join-Path $instRoot 'assets\logo.png') 'assets/logo.png'
Add-FileToZip $zip (Join-Path $instRoot 'assets\logo.ico') 'assets/logo.ico'
Add-FileToZip $zip (Join-Path $instRoot 'assets\default_wallpaper.jpg') 'assets/default_wallpaper.jpg'
Add-FileToZip $zip 'C:\emu-test\v2-apks\KernelSU_v3.3.1.apk' 'assets/KernelSU_v3.3.1.apk'
Copy-Item -Force (Join-Path $instRoot 'assets\logo.png') (Join-Path $relDir 'logo.png')

# Emu-CORE distribution (trim unused architectures & debug libs; use neo-emulator.exe for clean Task Manager name)
$emuDist = 'C:\emu-objs\distribution\emulator'
$hasNeoEmu = Test-Path (Join-Path $emuDist 'qemu\windows-x86_64\neo-emulator.exe')
$hasNeoHeadless = Test-Path (Join-Path $emuDist 'qemu\windows-x86_64\neo-emulator-headless.exe')

Add-DirToZip $zip $emuDist 'emulator' {
    param($file)
    $ext = $file.Extension.ToLowerInvariant()
    if ($ext -eq '.lib' -or $ext -eq '.pdb') { return $false }
    $n = $file.Name.ToLowerInvariant()
    if ($n -like 'qemu-system-aarch64*' -or $n -like 'qemu-system-armel*' -or $n -like 'qemu-system-i386*') { return $false }
    if ($hasNeoEmu -and $n -eq 'qemu-system-x86_64.exe') { return $false }
    if ($hasNeoHeadless -and $n -eq 'qemu-system-x86_64-headless.exe') { return $false }
    return $true
} {
    param($rel, $file)
    if (-not $hasNeoEmu -and $rel -ieq 'qemu/windows-x86_64/qemu-system-x86_64.exe') {
        return 'qemu/windows-x86_64/neo-emulator.exe'
    }
    if (-not $hasNeoHeadless -and $rel -ieq 'qemu/windows-x86_64/qemu-system-x86_64-headless.exe') {
        return 'qemu/windows-x86_64/neo-emulator-headless.exe'
    }
    return $rel
}

# Keymapper + profiles next to emulator.exe
Add-FileToZip $zip (Join-Path $root 'OS1-Keymapper\os1_keymapper.exe') 'emulator/os1_keymapper.exe'
Add-DirToZip $zip (Join-Path $root 'OS1-Keymapper\profiles') 'emulator/profiles'

# Platform-tools
Add-DirToZip $zip 'C:\emu-test\sdk\platform-tools' 'sdk/platform-tools'

# Clean factory AVD template (no userdata/cache qcow2)
$avdSrc = 'C:\emu-test\avd\OS1_14.avd'
foreach ($f in @('AVD.conf','config.ini','config.ini.landscape_gaming','config.ini.portrait_backup','quickbootChoice.ini')) {
    $fp = Join-Path $avdSrc $f
    if (Test-Path $fp) { Add-FileToZip $zip $fp "avd/OS1_14.avd/$f" }
}
Add-DirToZip $zip (Join-Path $avdSrc 'modem_simulator') 'avd/OS1_14.avd/modem_simulator'

$zip.Dispose()
$zipStream.Dispose()

Write-Host '=== [4/5] Preparing GitHub Release bundle & manifest.json ==='
$sysImgZip = Join-Path $root 'os1-v3-system-image.zip'
if (-not (Test-Path $sysImgZip)) { throw "Missing system image zip: $sysImgZip" }

function Link-Or-Copy([string]$src, [string]$dst) {
    if (Test-Path $dst) { Remove-Item -Force $dst }
    try {
        New-Item -ItemType HardLink -Path $dst -Target $src | Out-Null
    } catch {
        Copy-Item -Force $src $dst
    }
}

$ghPayload = Join-Path $ghDir 'Payload.zip'
$ghSysImg  = Join-Path $ghDir 'os1-v3-system-image.zip'
$ghWebExe  = Join-Path $ghDir 'NEO_RK14_WebSetup.exe'
Link-Or-Copy $payloadZip $ghPayload
Link-Or-Copy $sysImgZip  $ghSysImg
Copy-Item -Force $webSetupExe $ghWebExe

$payHash = (Get-FileHash -Algorithm SHA256 $payloadZip).Hash.ToLowerInvariant()
$sysHash = (Get-FileHash -Algorithm SHA256 $sysImgZip).Hash.ToLowerInvariant()
$paySize = (Get-Item $payloadZip).Length
$sysSize = (Get-Item $sysImgZip).Length

$manifestObj = [ordered]@{
    product     = 'NEO RK.14'
    version     = $version
    required_gb = 4.5
    assets      = @(
        [ordered]@{
            name   = 'Payload.zip'
            url    = 'Payload.zip'
            size   = $paySize
            sha256 = $payHash
            target = 'root'
        },
        [ordered]@{
            name   = 'os1-v3-system-image.zip'
            url    = 'os1-v3-system-image.zip'
            size   = $sysSize
            sha256 = $sysHash
            target = 'sysimg'
        }
    )
}
$manifestPath = Join-Path $ghDir 'manifest.json'
$manifestJson = $manifestObj | ConvertTo-Json -Depth 5
[System.IO.File]::WriteAllText($manifestPath, $manifestJson, (New-Object System.Text.UTF8Encoding($false)))

if (-not $WebOnly) {
    Write-Host '=== [5/5] Compiling SFX stub & assembling offline NEO_RK14_Setup.exe ==='
    $sfxDir = Join-Path $instRoot 'SfxStub'
    $sfxExe = Join-Path $outDir 'sfx_stub.exe'
    $vcBat  = 'C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvars64.bat'
    cmd /c "call `"$vcBat`" >nul && cd /d `"$sfxDir`" && rc /nologo /fo sfx.res sfx.rc && cl /nologo /O2 /MT /W3 /DUNICODE /D_UNICODE sfx_stub.cpp sfx.res user32.lib /Fe:`"$sfxExe`" /link /SUBSYSTEM:WINDOWS && mt.exe -nologo -manifest sfx.manifest -outputresource:`"$sfxExe`";1"
    if ($LASTEXITCODE -ne 0 -or -not (Test-Path $sfxExe)) { throw 'sfx_stub.exe compile failed' }

    $finalExe = Join-Path $relDir 'NEO_RK14_Setup.exe'
    if (Test-Path $finalExe) { Remove-Item -Force $finalExe }

    function Append-File([System.IO.FileStream]$dst, [string]$srcPath) {
        $offset = $dst.Position
        $src = [System.IO.File]::OpenRead($srcPath)
        try { $src.CopyTo($dst, 4 * 1024 * 1024) } finally { $src.Dispose() }
        $length = $dst.Position - $offset
        return @($offset, $length)
    }

    $outFs = [System.IO.File]::Create($finalExe)
    try {
        $null     = Append-File $outFs $sfxExe
        $uiMeta   = Append-File $outFs $setupUiExe
        $payMeta  = Append-File $outFs $payloadZip
        $sysMeta  = Append-File $outFs $sysImgZip

        $bw = New-Object System.IO.BinaryWriter($outFs, [System.Text.Encoding]::ASCII, $true)
        $bw.Write([int64]$uiMeta[0]);  $bw.Write([int64]$uiMeta[1])
        $bw.Write([int64]$payMeta[0]); $bw.Write([int64]$payMeta[1])
        $bw.Write([int64]$sysMeta[0]); $bw.Write([int64]$sysMeta[1])
        $bw.Write([System.Text.Encoding]::ASCII.GetBytes('NEOKPKG2'))
        $bw.Dispose()
    } finally {
        $outFs.Dispose()
    }
} else {
    Write-Host '=== [5/5] Skipped offline EXE (-WebOnly) ==='
}

Write-Host ''
Write-Host '--- Release Outputs ---'
Get-ChildItem $relDir -File | Select-Object Name, @{N='SizeMB';E={[math]::Round($_.Length/1MB,2)}} | Format-Table -AutoSize
Write-Host '--- GitHub Release Upload Folder (Release\github_release) ---'
Get-ChildItem $ghDir -File | Select-Object Name, @{N='SizeMB';E={[math]::Round($_.Length/1MB,2)}} | Format-Table -AutoSize
Write-Host 'DONE!'
