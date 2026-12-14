param(
    [string]$Glslc = ""
)

$ErrorActionPreference = "Stop"

if ($Glslc -eq "") {
    $sdk = $env:ANDROID_SDK_ROOT
    if (-not $sdk) { $sdk = $env:ANDROID_HOME }
    if (-not $sdk) { $sdk = Join-Path $env:LOCALAPPDATA "Android\Sdk" }
    $Glslc = Join-Path $sdk "ndk\26.1.10909125\shader-tools\windows-x86_64\glslc.exe"
}
if (-not (Test-Path $Glslc)) {
    throw "glslc not found: $Glslc"
}

$shaders = @(
    @{ Source = "default.vert.glsl"; Stage = "vert"; Name = "defaultVert" },
    @{ Source = "default.frag.glsl"; Stage = "frag"; Name = "defaultFrag" }
)

foreach ($shader in $shaders) {
    $source = Join-Path $PSScriptRoot $shader.Source
    $base = [System.IO.Path]::GetFileNameWithoutExtension($shader.Source)
    $output = Join-Path $PSScriptRoot "$base.spv.h"
    $words = & $Glslc "-fshader-stage=$($shader.Stage)" "--target-env=vulkan1.0" "-O" "-mfmt=c" "-o" "-" $source
    if ($LASTEXITCODE -ne 0) {
        throw "glslc failed for $source"
    }
    $guard = "LIBRETRODROID_VULKAN_SHADERS_" + ($base.ToUpper() -replace "\.", "_") + "_SPV_H"
    $lines = @(
        "#ifndef $guard",
        "#define $guard",
        "",
        "#include <cstdint>",
        "",
        "namespace libretrodroid {",
        "namespace spv {",
        "",
        "static const uint32_t $($shader.Name)[] ="
    )
    $lines += $words
    $lines += @(
        ";",
        "",
        "}",
        "}",
        "",
        "#endif"
    )
    [System.IO.File]::WriteAllText($output, (($lines -join "`n") + "`n"))
    Write-Output "wrote $output"
}
