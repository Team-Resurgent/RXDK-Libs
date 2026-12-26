# Give every function (and every symbol of a named data section) of the SDK libs
# its own COMDAT section, keeping the section name, then re-archive the libs.
#
# clang ignores -ffunction-sections/-fdata-sections for code and data placed with
# #pragma code_seg/data_seg/const_seg/bss_seg or __declspec(allocate): each such
# section is one plain section per object (libd3dx8 math\d3dxmath.cpp is a single
# 16 KB "D3DX" section), and the linker can only drop COMDAT sections, so titles
# got whole objects for one call. MSVC's /Gy made per-function COMDATs under the
# code_seg name; CoffSectionSplit.cs does the same to the objects, so a title's
# --gc-sections (/OPT:REF) drops unused library functions and tables one by one.
# It also gives every FDE of .eh_frame its own section tied to its function, so
# unwind tables (and, without exceptions, the C++ exception runtime) are dropped
# with the functions. See CoffSectionSplit.cs for what is split and why it is safe.
#
# Runs after the engine's build-sdk (scripts\compile.ps1) on build-out\obj, then
# rebuilds build-out\lib\<lib>.lib from build-out\lib\<lib>.rsp the way the
# engine archives (llvm-lib /NOLOGO, SOURCE_DATE_EPOCH fixed).
param(
    [string]$Root = (Join-Path $PSScriptRoot '..'),
    # Only these libs (compile.ps1 -Lib); default every lib in build-out\lib.
    [string[]]$Lib
)

$ErrorActionPreference = 'Stop'
$Root = [IO.Path]::GetFullPath($Root)

if (-not ('RxdkCoffSplit' -as [type])) {
    Add-Type -TypeDefinition ([IO.File]::ReadAllText((Join-Path $PSScriptRoot 'CoffSectionSplit.cs'))) -Language CSharp
}

# The RXDK LLVM toolchain, resolved as the engine does: RXDK_LLVM, else the install.
function Resolve-LlvmLib {
    $roots = @()
    if ($env:RXDK_LLVM) { $roots += $env:RXDK_LLVM.Trim() }
    $base = Join-Path $env:ProgramData 'RXDK\llvm'
    $roots += (Join-Path $base 'xbox-windows-x64'), $base
    foreach ($r in $roots) {
        $exe = Join-Path $r 'bin\llvm-lib.exe'
        if (Test-Path -LiteralPath $exe) { return $exe }
    }
    throw 'llvm-lib not found (set RXDK_LLVM to the RXDK LLVM toolchain root).'
}

$libDir = Join-Path $Root 'build-out\lib'
$rsps = @(Get-ChildItem -LiteralPath $libDir -Filter '*.rsp' -File | Sort-Object Name)
if ($Lib) {
    $rsps = @($rsps | Where-Object { $Lib -contains [IO.Path]::GetFileNameWithoutExtension($_.Name) })
}
if ($rsps.Count -eq 0) { throw "no lib response files in $libDir (run the SDK build first)" }

$seen = @{}
$objs = 0; $split = 0; $sections = 0; $fdes = 0
foreach ($rsp in $rsps) {
    foreach ($line in [IO.File]::ReadAllLines($rsp.FullName)) {
        $obj = $line.Trim().Trim('"')
        if (-not $obj -or $seen.ContainsKey($obj)) { continue }
        $seen[$obj] = $true
        $objs++
        $f = 0
        $n = [RxdkCoffSplit]::SplitFile($obj, [ref]$f)
        if ($n -gt 0) { $split++; $sections += $n }
        $fdes += $f
    }
}
Write-Host ('==> split-sections: {0} sections in {1} of {2} objects, {3} FDEs' -f $sections, $split, $objs, $fdes) -ForegroundColor Cyan

$llvmLib = Resolve-LlvmLib
$oldEpoch = $env:SOURCE_DATE_EPOCH
$env:SOURCE_DATE_EPOCH = '1704067200'   # the engine's ReproEpoch
Push-Location -LiteralPath $Root
try {
    foreach ($rsp in $rsps) {
        $name = [IO.Path]::GetFileNameWithoutExtension($rsp.Name)
        & $llvmLib /NOLOGO "/OUT:build-out/lib/$name.lib" "@build-out/lib/$($rsp.Name)"
        if ($LASTEXITCODE -ne 0) { throw "re-archiving $name.lib failed (exit $LASTEXITCODE)" }
    }
}
finally {
    Pop-Location
    $env:SOURCE_DATE_EPOCH = $oldEpoch
}
Write-Host ('OK  re-archived {0} libs' -f $rsps.Count) -ForegroundColor Green
