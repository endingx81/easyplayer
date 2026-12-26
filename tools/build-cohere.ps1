# Build cohere\cohere-cli.exe (Cohere Transcribe helper, v2.0.59).
# Needs transcribe.cpp v0.6.0 transcribe.lib (import lib generated
# from transcribe.dll exports) and the runtime DLLs
# (transcribe.dll + ggml*.dll) placed beside the helper exe.
# Usage: build-cohere.ps1 -TranscribeLib D:\path\transcribe.lib `
#          -RuntimeDir D:\path\with\dlls
param(
  [Parameter(Mandatory=$true)][string]$TranscribeLib,
  [Parameter(Mandatory=$true)][string]$RuntimeDir
)
$ErrorActionPreference = 'Stop'
$proj = 'D:\coding\visualstudio\easyplayer'
$vc = 'C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat'
$outDir = Join-Path $proj 'bin\Release\cohere'
New-Item -ItemType Directory -Force $outDir | Out-Null
$src = Join-Path $proj 'src\cohere-cli.cpp'
$inc = Join-Path $proj 'third_party\transcribe'
cmd /c "`"$vc`" >nul 2>&1 && cl /nologo /O2 /EHsc /utf-8 /W4 /I `"$inc`" `"$src`" /link `"$TranscribeLib`" /out:`"$outDir\cohere-cli.exe`""
if ($LASTEXITCODE -ne 0) { throw "cohere-cli build failed: $LASTEXITCODE" }
Copy-Item (Join-Path $RuntimeDir '*.dll') $outDir -Force
Get-ChildItem $outDir | Sort-Object Name | ForEach-Object { "{0} {1}" -f $_.Name, $_.Length }
