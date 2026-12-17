# Windows PowerShell 5.1: build GPL XBSX2 as a native DLL for ONE Hub APPX.
# Does NOT build/install any XBSX2 APPX or register an emulator protocol.
[CmdletBinding()]
param(
 [string]$Root=(Split-Path -Parent $PSScriptRoot),
 # The same as the published XBSX2: every Xbox Series has AVX2, and the GS is faster built for it.
 [ValidateSet("Release AVX2","Release","Debug")][string]$Configuration="Release AVX2",
 [string]$OutputDir=""
)
Set-StrictMode -Version Latest
$ErrorActionPreference="Stop"
$root=[IO.Path]::GetFullPath($Root)
$sourceRevision=(& git -C $root rev-parse HEAD | Out-String).Trim()
if($LASTEXITCODE -ne 0 -or $sourceRevision -notmatch '^[0-9a-f]{40}$'){throw "HUB_PS2_SOURCE_REVISION_UNKNOWN"}
$sourceDirty=(& git -C $root status --porcelain --untracked-files=no | Out-String).Trim()
if($LASTEXITCODE -ne 0 -or $sourceDirty){throw "HUB_PS2_SOURCE_DIRTY"}
$project=Join-Path $root "pcsx2-uwp\pcsx2-uwp.vcxproj"
if(!(Test-Path -LiteralPath $project)){throw "XBSX2_PROJECT_MISSING"}
if(!(Select-String -LiteralPath $project -Pattern 'UaiBrainHubEmbedded' -Quiet)){
 throw "NOT_AN_EMBEDDED_XBSX2_BRANCH"
}
if(!$OutputDir){$OutputDir=Join-Path $root "build\embedded-ps2"}
$output=[IO.Path]::GetFullPath($OutputDir)
[IO.Directory]::CreateDirectory($output)|Out-Null
$vswhere=Join-Path ([Environment]::GetFolderPath("ProgramFilesX86")) "Microsoft Visual Studio\Installer\vswhere.exe"
$msbuild=$null
if(Test-Path -LiteralPath $vswhere){
 $installed=@(& $vswhere -latest -products '*' -requires Microsoft.Component.MSBuild -property installationPath)
 foreach($one in $installed){
  $candidate=Join-Path $one "MSBuild\Current\Bin\MSBuild.exe"
  if(Test-Path -LiteralPath $candidate){$msbuild=$candidate;break}
 }
}
if(!$msbuild){
 foreach($candidate in @(
 "E:\Microsoft Visual Studio\18\Community\MSBuild\Current\Bin\MSBuild.exe",
 "C:\Program Files\Microsoft Visual Studio\18\Community\MSBuild\Current\Bin\MSBuild.exe",
 "C:\Program Files\Microsoft Visual Studio\2022\Community\MSBuild\Current\Bin\MSBuild.exe"
 )){
  if(Test-Path $candidate){$msbuild=$candidate;break}
 }
}
if(!$msbuild){throw "MSBUILD_NOT_FOUND: install VS2026/2022 C++ UWP tools"}
# The PCSX2 repo does not track compiled deps; an empty checkout cannot
# provide FreeType, Zstd, zlib, DirectX-Headers, SDL, etc. /restore alone also
# does not restore old packages.config. Bootstrap once, reuse on later builds.
$ensure=Join-Path $PSScriptRoot "Ensure-EmbeddedHubDependencies.ps1"
if(-not (Test-Path -LiteralPath $ensure -PathType Leaf)){
 throw "HUB_PS2_DEPENDENCY_BOOTSTRAP_MISSING=$ensure"
}
& $ensure -Root $root
if(-not $?){throw "HUB_PS2_DEPENDENCY_BOOTSTRAP_FAILED"}
# Use one compiler version and WindowsStore/UWP SDK for Hub and embedded core.
$props=@(
 "/p:Configuration=$Configuration",
 "/p:Platform=x64",
 "/p:UaiBrainHubEmbedded=true",
 "/p:GenerateAppxPackageOnBuild=false",
 "/p:AppxPackageSigningEnabled=false",
 "/p:SolutionDir=$($root.TrimEnd('\'))\",
 "/p:OutDir=$($output.TrimEnd('\'))\"
)
$log=Join-Path $output "embedded-ps2-msbuild.log"
# Query the *evaluated* MSBuild settings, not paths inferred from a successful
# compiler exit code. This catches property-sheet overrides or wrong targets.
$evaluation=@(& $msbuild $project "/nologo" "/getProperty:ConfigurationType,TargetName,TargetExt,OutDir,TargetPath" @props)
if($LASTEXITCODE -ne 0){throw "HUB_PS2_MSBUILD_PROPERTIES_FAILED"}
try {
 $evaluated=($evaluation -join [Environment]::NewLine) | ConvertFrom-Json
 $actual=$evaluated.Properties
 if(-not $actual){throw "MSBuild returned no evaluated properties"}
} catch {
 throw "HUB_PS2_MSBUILD_PROPERTIES_INVALID: $($evaluation -join ' ')"
}
Write-Host "HUB_PS2_CONFIGURATION_TYPE=$($actual.ConfigurationType)"
Write-Host "HUB_PS2_TARGET_NAME=$($actual.TargetName)"
Write-Host "HUB_PS2_TARGET_EXT=$($actual.TargetExt)"
Write-Host "HUB_PS2_EVALUATED_OUTDIR=$($actual.OutDir)"
Write-Host "HUB_PS2_EVALUATED_TARGET=$($actual.TargetPath)"
if($actual.ConfigurationType -ne "DynamicLibrary" -or
   $actual.TargetName -ne "uaibrain_ps2_embedded"){
 throw "HUB_PS2_WRONG_BUILD_TARGET: expected embedded native DLL, not UWP application"
}
# VS18/UWP may append the vcxproj directory name to OutDir even when
# /p:OutDir points at build\embedded-ps2. Respect the evaluated path,
# but never accept output from another project or an unrelated directory.
$runtimeOutput=[IO.Path]::GetFullPath([string]$actual.OutDir).TrimEnd('\')
$allowedOutputs=@($output.TrimEnd('\'),(Join-Path $output "pcsx2-uwp").TrimEnd('\'))
if($runtimeOutput -notin $allowedOutputs){
 throw "HUB_PS2_OUTPUT_DIR_MISMATCH: expected one of $($allowedOutputs -join ', ') got $runtimeOutput"
}
$target=[IO.Path]::GetFullPath([string]$actual.TargetPath)
$expectedTarget=Join-Path $runtimeOutput "uaibrain_ps2_embedded.dll"
if($actual.TargetExt -ne ".dll" -or $target -ine $expectedTarget){
 throw "HUB_PS2_TARGET_PATH_MISMATCH: expected $expectedTarget got $target"
}
Write-Host "HUB_PS2_EFFECTIVE_RUNTIME_DIR=$runtimeOutput"
# An old DLL/import library can survive a changed property sheet or a failed
# incremental link. Clear only the two expected outputs before the build so a
# successful MSBuild exit must actually produce the embedded core artifacts.
$runtimeMarker=Join-Path $output "embedded-runtime-dir.txt"
if(Test-Path -LiteralPath $runtimeMarker -PathType Leaf){
 Remove-Item -LiteralPath $runtimeMarker -Force
}
foreach($artifact in @("uaibrain_ps2_embedded.dll","uaibrain_ps2_embedded.lib")){
 $old=Join-Path $runtimeOutput $artifact
 if(Test-Path -LiteralPath $old -PathType Leaf){
  Remove-Item -LiteralPath $old -Force
 }
}
Write-Host "HUB_PS2_OLD_BINARY_OUTPUTS_CLEARED=YES"
Write-Host "HUB_PS2_BUILDING_EMBEDDED_DLL_WITH=$msbuild"
Write-Host "HUB_PS2_MSBUILD_LOG=$log"
# The complete compiler output is retained in the logfile. The console only
# shows errors/summary, avoiding megabytes of unrelated third-party sources.
& $msbuild $project "/restore" "/m:2" "/t:Build" "/verbosity:minimal" "/consoleloggerparameters:ErrorsOnly;Summary" "/fileLogger" ("/fileLoggerParameters:LogFile="+$log+";Verbosity=normal") @props
if($LASTEXITCODE -ne 0){throw "HUB_PS2_EMBEDDED_BUILD_FAILED=$LASTEXITCODE; LOG=$log"}
$dll=Join-Path $runtimeOutput "uaibrain_ps2_embedded.dll"
$lib=Join-Path $runtimeOutput "uaibrain_ps2_embedded.lib"
if(!(Test-Path -LiteralPath $dll -PathType Leaf) -or
   !(Test-Path -LiteralPath $lib -PathType Leaf)){
 Write-Host "HUB_PS2_OUTPUT_DIAGNOSTICS:" -ForegroundColor Yellow
 # Report the exact evaluated target and any linker warnings. Do not copy a
 # similarly named stale binary from a separate UWP app or previous build.
 Write-Host "  EVALUATED_TARGET=$($actual.TargetPath)"
 foreach($path in @($actual.TargetPath,$dll,$lib)){
  if($path -and (Test-Path -LiteralPath $path -PathType Leaf)){
   $item=Get-Item -LiteralPath $path
   Write-Host "  FOUND=$($item.FullName) size=$($item.Length) modified=$($item.LastWriteTimeUtc.ToString('o'))"
  }
 }
 if(Test-Path -LiteralPath $log -PathType Leaf){
  Select-String -LiteralPath $log -Pattern 'warning [A-Z]+[0-9]+','->.*(dll|lib)','link.exe','/OUT:' |
   Select-Object -Last 18 | ForEach-Object { Write-Host ("  LOG: "+$_.Line) }
 }
 throw "HUB_PS2_BINARY_MISSING: $dll / $lib; inspect HUB_PS2_EVALUATED_TARGET and MSBuild log"
}
$resources=Join-Path $runtimeOutput "resources"
if(!(Test-Path -LiteralPath $resources -PathType Container)){
 throw "HUB_PS2_RESOURCES_MISSING=$resources"
}
# Reject a DLL that would be rejected by the native Arara loader before boot.
# Use the same VS installation as MSBuild, rather than relying on PATH.
$vsRoot=Split-Path -Parent (Split-Path -Parent (Split-Path -Parent (Split-Path -Parent $msbuild)))
$dumpbin=Get-ChildItem -Path (Join-Path $vsRoot 'VC\Tools\MSVC\*\bin\Hostx64\x64\dumpbin.exe') -File -ErrorAction SilentlyContinue |
 Sort-Object FullName -Descending | Select-Object -First 1
if(!$dumpbin){throw "HUB_PS2_DUMPBIN_NOT_FOUND"}
$exports=(& $dumpbin.FullName /nologo /exports $dll | Out-String)
if($LASTEXITCODE -ne 0){throw "HUB_PS2_EXPORT_INSPECTION_FAILED"}
foreach($symbol in @(
 'uaibrain_ps2_core_api_v2','uaibrain_ps2_core_session_state_v2','uaibrain_ps2_core_release_v2',
 'uaibrain_ps2_core_menu_submit_v2','uaibrain_ps2_core_menu_result_v2','uaibrain_ps2_core_menu_paused_v2',
 'uaibrain_ps2_core_menu_disc_v2','uaibrain_ps2_core_menu_exit_save_v2',
 'uaibrain_ps2_core_menu_image_v1','uaibrain_ps2_core_menu_present_v1','uaibrain_ps2_core_menu_values_v1','uaibrain_ps2_core_menu_details_v1',
 'uaibrain_ps2_core_menu_frame_v1','uaibrain_ps2_core_menu_state_v1','uaibrain_ps2_core_menu_bind_pad_v1',
 'uaibrain_ps2_core_menu_error_v1',
 'uaibrain_ps2_core_create_hdd_v2','uaibrain_ps2_core_create_card_v2','uaibrain_ps2_core_backup_card_v2',
        'uaibrain_ps2_core_audio_options_v2',
        'uaibrain_ps2_core_usb_subtypes_v2',
        'uaibrain_ps2_core_usb_options_v2',
        'uaibrain_ps2_core_usb_binding_v2','uaibrain_ps2_core_bind_achievement_memory_v1'
)){
 if($exports -notmatch ('(?m)\b'+[regex]::Escape($symbol)+'\s*$')){
  throw "HUB_PS2_REQUIRED_EXPORT_MISSING=$symbol"
 }
}
Write-Host "HUB_PS2_REQUIRED_EXPORTS_OK"
# The widescreen and no-interlace patches are not in the source: like the project's own builds, take
# the published set. Without it every game opens with an error and those options do nothing.
$patches=Join-Path $resources "patches.zip"
$patchesUrl="https://github.com/PCSX2/pcsx2_patches/releases/download/latest/patches.zip"
for($attempt=1;;++$attempt){
 try{Invoke-WebRequest -Uri $patchesUrl -OutFile $patches -UseBasicParsing -TimeoutSec 120;break}
 catch{if($attempt -ge 4){throw "HUB_PS2_PATCHES_DOWNLOAD_FAILED: $_"};Start-Sleep -Seconds (5*$attempt)}
}
Add-Type -AssemblyName System.IO.Compression.FileSystem
$archive=[IO.Compression.ZipFile]::OpenRead($patches)
try{$patchCount=@($archive.Entries | Where-Object {$_.FullName -like '*.pnach'}).Count}finally{$archive.Dispose()}
if($patchCount -lt 500){throw "HUB_PS2_PATCHES_INCOMPLETE=$patchCount"}
Write-Host "HUB_PS2_PATCHES=$patchCount sha256=$((Get-FileHash -LiteralPath $patches -Algorithm SHA256).Hash.ToLowerInvariant())"
$afterRevision=(& git -C $root rev-parse HEAD | Out-String).Trim()
if($LASTEXITCODE -ne 0 -or $afterRevision -ne $sourceRevision){throw "HUB_PS2_SOURCE_CHANGED"}
$sourceDirty=(& git -C $root status --porcelain --untracked-files=no | Out-String).Trim()
if($LASTEXITCODE -ne 0 -or $sourceDirty){throw "HUB_PS2_SOURCE_CHANGED"}
$provenance=@{schema=1;revision=$sourceRevision;sha256=(Get-FileHash -LiteralPath $dll -Algorithm SHA256).Hash.ToLowerInvariant()}
[IO.File]::WriteAllText((Join-Path $runtimeOutput "PS2-Build-Provenance.json"),($provenance | ConvertTo-Json -Compress),[Text.UTF8Encoding]::new($false))
# Publish the exact, validated DLL directory for the single APPX orchestrator.
# Never guess where MSBuild wrote the DLL or copy a stale standalone binary.
$runtimeMarker=Join-Path $output "embedded-runtime-dir.txt"
[IO.File]::WriteAllText($runtimeMarker,$runtimeOutput,[Text.UTF8Encoding]::new($false))
Write-Host "HUB_PS2_RUNTIME_MARKER=$runtimeMarker"
Write-Host "HUB_PS2_EMBEDDED_BUILD_OK" -ForegroundColor Green
Write-Host "HUB_PS2_EMBEDDED_DLL=$dll"
Write-Host "HUB_PS2_EMBEDDED_IMPLIB=$lib"
Write-Host "HUB_PS2_EMBEDDED_RUNTIME_DIR=$runtimeOutput"
Write-Host "HUB_PS2_FORK_SOURCE_DIR=$root"
Write-Host "ONE_APPX=yes; gameplay hardware validation pending"
