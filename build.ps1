param(
    [string]$LlvmBin,
    [string]$OutputDirectory = 'dist',
    [switch]$RunTests
)

$ErrorActionPreference = 'Stop'
$root = $PSScriptRoot
$out = if ([IO.Path]::IsPathRooted($OutputDirectory)) { $OutputDirectory } else { Join-Path $root $OutputDirectory }
$buildDir = Join-Path $root '.build'
New-Item -ItemType Directory -Force $out, $buildDir | Out-Null
$exe = Join-Path $out 'PathRoost.exe'
$source = Join-Path $root 'src'
$core = (Join-Path $source 'filesystem.cpp'), (Join-Path $source 'workspaces.cpp')
$files = @(Join-Path $source 'main.cpp') + $core
$smokeSource = Join-Path $root 'tests\smoke.cpp'
$smoke = Join-Path $buildDir 'smoke.exe'

Push-Location $source
try {
    if ($LlvmBin) {
        if (-not [IO.Path]::IsPathRooted($LlvmBin)) { $LlvmBin = Join-Path $root $LlvmBin }
        $resource = Join-Path $buildDir 'app-llvm.res'
        & (Join-Path $LlvmBin 'llvm-rc.exe') /no-preprocess /fo $resource app.rc
        if ($LASTEXITCODE) { throw 'Resource compilation failed.' }
        $compiler = Join-Path $LlvmBin 'clang++.exe'
        $linker = Join-Path $LlvmBin 'ld.lld.exe'
        $flags = '--target=x86_64-w64-windows-gnu', "--ld-path=$linker", '-std=c++17', '-Os',
            '-DNDEBUG', '-DUNICODE', '-D_UNICODE', '-DNOMINMAX', '-DWINVER=0x0A00', '-D_WIN32_WINNT=0x0A00',
            '-Wall', '-Wextra', '-static', '-municode'
        $libs = '-lshell32', '-lshlwapi', '-lole32', '-luuid', '-luser32'
        & $compiler @flags -s -mwindows @files $resource -o $exe @libs -lcomctl32 -lgdi32 -ldwmapi -luxtheme
        if ($LASTEXITCODE) { throw 'C++ compilation failed.' }
        if ($RunTests) {
            & $compiler @flags $smokeSource @core -o $smoke @libs
            if ($LASTEXITCODE) { throw 'Smoke test compilation failed.' }
        }
    } else {
        if (-not (Get-Command cl.exe -ErrorAction SilentlyContinue)) {
            throw 'Run from the x64 Native Tools Command Prompt, or provide -LlvmBin with the absolute LLVM-MinGW bin path.'
        }
        if ($env:VSCMD_ARG_TGT_ARCH -ne 'x64') { throw 'Use an x64 MSVC developer shell.' }
        $resource = Join-Path $buildDir 'app.res'
        & rc.exe /nologo /fo $resource app.rc
        if ($LASTEXITCODE) { throw 'Resource compilation failed.' }
        $flags = '/nologo', '/std:c++17', '/EHsc', '/utf-8', '/O2', '/MT', '/W4',
            '/DNDEBUG', '/DUNICODE', '/D_UNICODE', '/DNOMINMAX', '/DWINVER=0x0A00', '/D_WIN32_WINNT=0x0A00',
            "/Fo$buildDir\"
        $libs = 'shell32.lib', 'shlwapi.lib', 'ole32.lib', 'uuid.lib', 'user32.lib'
        & cl.exe @flags "/Fe$exe" @files $resource /link /SUBSYSTEM:WINDOWS /MANIFEST:NO @libs comctl32.lib gdi32.lib dwmapi.lib uxtheme.lib
        if ($LASTEXITCODE) { throw 'C++ compilation failed.' }
        if ($RunTests) {
            & cl.exe @flags "/Fe$smoke" $smokeSource @core /link /SUBSYSTEM:CONSOLE @libs
            if ($LASTEXITCODE) { throw 'Smoke test compilation failed.' }
        }
    }
    if ($RunTests) {
        $fixture = New-Item -ItemType Directory -Path (Join-Path $buildDir ('smoke-' + [guid]::NewGuid().ToString('N')))
        & $smoke $fixture.FullName
        if ($LASTEXITCODE) { throw 'Smoke tests failed.' }
    }
    Get-Item -LiteralPath $exe | Select-Object FullName, Length
} finally {
    Pop-Location
}
