param([switch]$Check, [string]$KernelImage, [ValidateRange(1, 100)][int]$BenchmarkRuns, [string]$Qemu)
$ErrorActionPreference = 'Stop'

function Invoke-Tool {
    param([string]$Tool, [string[]]$Arguments)
    & $Tool @Arguments
    if ($LASTEXITCODE -ne 0) { throw "$Tool failed with exit code $LASTEXITCODE" }
}

function Invoke-Guest {
    param([string]$Image, [string]$Options = '', [int]$ExitCode = 0, [string]$Executable = 'emu.exe')
    $start = New-Object System.Diagnostics.ProcessStartInfo
    $start.FileName = (Join-Path $PWD.Path "$build\$Executable")
    $start.Arguments = '"' + $Image + '" ' + $Options
    $start.WorkingDirectory = $PWD.Path
    $start.UseShellExecute = $false
    $start.RedirectStandardOutput = $true
    $start.RedirectStandardError = $true
    $child = [System.Diagnostics.Process]::Start($start)
    try {
        $stdout = $child.StandardOutput.ReadToEndAsync()
        $stderr = $child.StandardError.ReadToEndAsync()
        if (-not $child.WaitForExit(15000)) {
            Stop-Process -Id $child.Id
            throw "$Executable did not stop within 15 seconds"
        }
        if ($child.ExitCode -ne $ExitCode) { throw "$Executable exited $($child.ExitCode): $($stderr.Result)" }
        return @{ Out = $stdout.Result; Err = $stderr.Result }
    } finally { $child.Dispose() }
}

function Build-Guest {
    param([string]$Name, [string]$Define = '')
    $args = @('--target=x86_64-unknown-none-elf', '-c', "$emu\tests\mini-guest.S", '-o', "$build\$Name.o")
    if ($Define) { $args += "-D$Define" }
    Invoke-Tool clang $args
    Invoke-Tool ld.lld (@('-m', 'elf_x86_64', '--no-undefined', '--image-base=0x100000',
                           '-Ttext=0x100000', '--entry=entry', '--oformat=binary', "$build\$Name.o", '-o', "$build\$Name.bin"))
    return "$build\$Name.bin"
}

Push-Location (Join-Path $PSScriptRoot '..\..\..')
try {
    $build = 'build\windows\aarch64\release'
    $null = New-Item -ItemType Directory -Force -Path $build
    $flags = @('--target=aarch64-w64-windows-gnu', '-march=armv8.1-a', '-mno-outline-atomics',
               '-ffixed-x18', '-mbranch-protection=standard', '-O2', '-std=c11', '-ffreestanding',
               '-fno-builtin', '-ffunction-sections', '-fdata-sections', '-fstack-protector-strong',
               '-mstack-protector-guard=global', '-Wall', '-Wextra', '-Werror', '-Wconversion',
               '-Wshadow', '-Wstrict-prototypes', '-Wvla', '-Wframe-larger-than=32768', '-Isrc\shared')
    $shared = 'src\shared'
    $emu = 'src\projects\emu'
    $sources = @('base.c', 'memory.c', 'os_windows.c', 'io_windows.c' | ForEach-Object { "$shared\$_" })
    $sources += @('main', 'x86', 'x86_crypto', 'pc', 'multiboot', 'multiboot2', 'linux_boot', 'disk', 'net' |
                   ForEach-Object { "$emu\$_.c" })
    $objects = @()
    foreach ($source in $sources) {
        $object = "$build\$([IO.Path]::GetFileNameWithoutExtension($source)).obj"
        Invoke-Tool clang ($flags + @('-c', $source, '-o', $object))
        $objects += $object
    }
    Invoke-Tool clang (@('--target=aarch64-w64-windows-gnu', '-c', "$shared\arch_aarch64.S",
                         '-o', "$build\arch.obj"))
    Invoke-Tool llvm-dlltool (@('-m', 'arm64', '-d', "$shared\ntdll_arm64.def", '-l', "$build\ntdll.lib"))
    $link = @('-flavor', 'link', '/machine:arm64', '/subsystem:console,10.0', '/entry:windows_entry',
              '/nodefaultlib', '/dynamicbase', '/highentropyva', '/nxcompat', '/cetcompat', '/opt:ref', '/WX')
    Invoke-Tool ld.lld ($link + @("/out:$build\emu.exe") + $objects + @("$build\arch.obj", "$build\ntdll.lib"))
    $pe = (Invoke-Tool llvm-readobj (@('--file-headers', '--sections', '--coff-imports',
                                    '--coff-load-config', '--coff-basereloc', '--coff-debug-directory',
                                    "$build\emu.exe"))) -join "`n"
    $imports = [regex]::Matches($pe, '(?m)^  Name: (\S+\.dll)\s*$')
    if ($imports.Count -ne 1 -or $imports[0].Groups[1].Value -ne 'ntdll.dll' -or
        $pe -notmatch 'IMAGE_FILE_MACHINE_ARM64' -or $pe -notmatch 'IMAGE_DLL_CHARACTERISTICS_DYNAMIC_BASE' -or
        $pe -notmatch 'IMAGE_DLL_CHARACTERISTICS_HIGH_ENTROPY_VA' -or $pe -notmatch 'IMAGE_DLL_CHARACTERISTICS_NX_COMPAT' -or
        $pe -notmatch 'IMAGE_DLL_CHARACTERISTICS_EX_CET_COMPAT' -or $pe -notmatch 'LoadConfigTableSize: 0x140' -or
        $pe -match '(?s)Characteristics \[ [^\]]*IMAGE_SCN_MEM_EXECUTE[^\]]*IMAGE_SCN_MEM_WRITE' -or
        $pe -match '(?s)Characteristics \[ [^\]]*IMAGE_SCN_MEM_WRITE[^\]]*IMAGE_SCN_MEM_EXECUTE') {
        throw 'emu.exe failed the ARM64 PE import and hardening audit'
    }
    $cookie = [Convert]::ToUInt64(([regex]::Match($pe, 'SecurityCookie: 0x([0-9a-fA-F]+)')).Groups[1].Value, 16)
    $imageBase = [Convert]::ToUInt64(([regex]::Match($pe, 'ImageBase: 0x([0-9a-fA-F]+)')).Groups[1].Value, 16)
    $config = [Convert]::ToUInt64(([regex]::Match($pe, 'LoadConfigTableRVA: 0x([0-9a-fA-F]+)')).Groups[1].Value, 16)
    $writable = $false
    foreach ($section in [regex]::Matches($pe, '(?ms)^  Section \{\s*(.*?)^  \}')) {
        $description = $section.Groups[1].Value
        if ($description -notmatch 'IMAGE_SCN_MEM_WRITE') { continue }
        $rva = [Convert]::ToUInt64(([regex]::Match($description, 'VirtualAddress: 0x([0-9a-fA-F]+)')).Groups[1].Value, 16)
        $size = [Convert]::ToUInt64(([regex]::Match($description, 'VirtualSize: 0x([0-9a-fA-F]+)')).Groups[1].Value, 16)
        if ($cookie -ge $imageBase + $rva -and $cookie + 8 -le $imageBase + $rva + $size) { $writable = $true }
    }
    $relocation = 'Type: DIR64\s+Address: 0x' + ('{0:X}' -f ($config + 88)) + '\s'
    if (-not $writable -or $pe -notmatch $relocation) { throw 'emu.exe security cookie is not writable and relocated' }
    Write-Output "Built $build\emu.exe (ntdll.dll only)"
    if ($Check) {
        Invoke-Tool clang ($flags + @('-c', "$emu\tests\windows-runtime.c", '-o', "$build\windows-runtime.obj"))
        Invoke-Tool ld.lld ($link + @("/out:$build\windows-runtime.exe", "$build\windows-runtime.obj",
                                      "$build\base.obj", "$build\memory.obj", "$build\os_windows.obj",
                                      "$build\arch.obj", "$build\ntdll.lib"))
        $null = Invoke-Guest '' -Executable 'windows-runtime.exe'
        Invoke-Tool clang ($flags + @('-DWINDOWS_TEST_UNSET_COOKIE', '-c', "$shared\os_windows.c",
                                       '-o', "$build\windows-unset-cookie.obj"))
        Invoke-Tool ld.lld ($link + @("/out:$build\windows-unset-cookie.exe", "$build\windows-runtime.obj",
                                      "$build\base.obj", "$build\memory.obj", "$build\windows-unset-cookie.obj",
                                      "$build\arch.obj", "$build\ntdll.lib"))
        $null = Invoke-Guest '' -ExitCode 126 -Executable 'windows-unset-cookie.exe'
        Write-Output 'PASS: loader canary, unset-cookie rejection, OS entropy, VM decommit/recommit, and arena recovery'

        $image = Build-Guest "mini guest $([char]0x00e4)"
        $full = Invoke-Guest $image
        if ($full.Out.TrimEnd() -cne 'mini-guest: x86-64 ok') { throw "Unexpected guest output: $($full.Out)" }
        $marker = Invoke-Guest $image '--until-serial "mini-guest: x86-64"'
        if ($marker.Out -cne 'mini-guest: x86-64') { throw "Unexpected serial marker: $($marker.Out)" }
        $missing = Invoke-Guest "$build\missing-guest.bin" '' 1
        if ($missing.Err -notmatch 'open guest image') { throw "Missing guest diagnostic: $($missing.Err)" }
        Write-Output 'PASS: native Windows ARM64 guest boot, Unicode path, and serial checkpoint'
    }
    if ($Check -or $Qemu) {
        $diff = Build-Guest 'emu_differential_guest' 'EMU_DIFFERENTIAL'
        $diffArgs = @("$emu\tests\check-differential.mjs", "$build\emu.exe", $diff)
        if ($Qemu) { $diffArgs += @('--qemu', $Qemu) }
        Invoke-Tool node $diffArgs
    }
    if ($KernelImage) {
        $boot = Invoke-Guest $KernelImage ('--serial-input "echo windows-arm64-boot' + "`nexit`n" + '"')
        if ($boot.Out -notmatch 'greenfield>' -or $boot.Out -notmatch '(?m)^windows-arm64-boot\r?$') {
            throw "Greenfield shell did not execute the command: $($boot.Out)"
        }
        Write-Output 'PASS: native Windows ARM64 emulator booted Greenfield and ran a shell command'
        if ($Check) {
            Invoke-Tool node @("$emu\tests\check-stdin.mjs", "$build\emu.exe", $KernelImage)
            Invoke-Tool node @("$emu\tests\check-stdin.mjs", "$build\emu.exe", $KernelImage, '--cpus', '2')
        }
    }
    if ($BenchmarkRuns) {
        if (-not $KernelImage) { throw '-BenchmarkRuns requires -KernelImage' }
        $loop = Build-Guest 'emu_bench_guest' 'EMU_BENCH'
        $pages = Build-Guest 'emu_bench_pages' 'EMU_BENCH_PAGES'
        $rep = Build-Guest 'emu_bench_rep' 'EMU_BENCH_REP'
        Invoke-Tool node @("$emu\tests\bench.mjs", "$BenchmarkRuns", "$build\emu.exe", $KernelImage, $loop, $pages, $rep)
    }
} finally { Pop-Location }
