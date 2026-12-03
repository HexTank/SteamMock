# ---------------------------------------------------------------------------
#  check-format.ps1 - fail if a hand-written file is not clang-format clean.
# ---------------------------------------------------------------------------
#  The generated files are deliberately out of scope: a test byte-compares them
#  against what steammock_codegen writes, so a formatter must never touch one.
#  The same goes for external/, which is other people's code.
#
#  Run it the way CI does:
#
#      pwsh -File tools/check-format.ps1
#
#  Exits 0 when every file in scope is clean, 1 when one is not, and 2 when the
#  run cannot be trusted at all: clang-format missing, `git ls-files` failing, or
#  nothing found to check.
# ---------------------------------------------------------------------------

# Continue, not Stop: clang-format reports its violations on stderr, and a
# native command's stderr becomes an error record under Stop - which would end
# the run before the file that caused it could be named.
$ErrorActionPreference = 'Continue'

$root = Split-Path -Parent $PSScriptRoot
Push-Location $root
try {
    # clang-format comes from an LLVM install, or from the Visual Studio C++
    # Clang component. Look for both rather than assume one layout - and skip
    # the ARM64 toolset, which is present on an x64 install but cannot run here.
    $candidates = @()
    $onPath = Get-Command clang-format -ErrorAction SilentlyContinue
    if ($onPath) { $candidates += $onPath.Source }
    $candidates += 'C:\Program Files\LLVM\bin\clang-format.exe'
    $candidates += (Get-ChildItem `
        'C:\Program Files\Microsoft Visual Studio\*\*\VC\Tools\Llvm\*\bin\clang-format.exe', `
        'C:\Program Files (x86)\Microsoft Visual Studio\*\*\VC\Tools\Llvm\*\bin\clang-format.exe' `
        -ErrorAction SilentlyContinue |
        Where-Object { $_.FullName -notmatch '\\ARM64\\' } |
        Select-Object -ExpandProperty FullName)
    $candidates = @($candidates | Where-Object { $_ -and (Test-Path $_) } | Select-Object -Unique)

    # Two Visual Studio installs can each carry a Clang component, and an older
    # install's clang-format is not the one .clang-format was written against.
    # Take the newest version on the machine, not whichever path a glob returned
    # first: 12 spells a lambda differently from 19, and the gate would name files
    # that are already clean.
    $clangFormat = $null
    $newest = $null
    foreach ($candidate in $candidates) {
        $text = (& $candidate --version 2>$null | Out-String)
        $version = if ($text -match 'version (\d+)\.(\d+)\.(\d+)') {
            [version]($matches[1] + '.' + $matches[2] + '.' + $matches[3])
        } else { [version]'0.0.0' }
        if (-not $newest -or $version -gt $newest) {
            $newest = $version
            $clangFormat = $candidate
        }
    }
    if (-not $clangFormat) {
        Write-Host 'clang-format was not found.'
        Write-Host 'Install LLVM, or the Visual Studio "C++ Clang Compiler for Windows" component.'
        exit 2
    }

    # Cached and untracked both, so a brand-new file is checked before it is
    # ever staged - otherwise the gate has a blind spot exactly when a file is
    # most likely to be badly formatted.
    $files = @(git ls-files --cached --others --exclude-standard '*.cpp' '*.hpp' '*.h') |
        Where-Object { $_ -notlike 'external/*' -and $_ -notlike 'src/generated/*' }

    # A gate that cannot trust its own inputs has to say so rather than report the
    # emptiness as a pass: `git ls-files` failing leaves nothing to check, and so
    # does a filter that matches nothing, and "clean: 0 files" with exit 0 is the
    # one answer that hides both.
    if ($LASTEXITCODE -ne 0) {
        Write-Host 'git ls-files failed, so nothing was checked.'
        exit 2
    }
    if ($files.Count -eq 0) {
        Write-Host 'no files were found to check, which is not the same as clean.'
        exit 2
    }

    $dirty = @()
    foreach ($file in $files) {
        $report = & $clangFormat --style=file --dry-run --Werror $file 2>&1
        if ($LASTEXITCODE -ne 0) {
            $dirty += $file
            if ($dirty.Count -le 10) {
                Write-Host ("  {0}: {1}" -f $file, (($report | Select-Object -First 1) -join ''))
            }
        }
    }

    if ($dirty.Count -gt 0) {
        Write-Host ''
        Write-Host ("{0} of {1} files are not clang-format clean." -f $dirty.Count, $files.Count)
        Write-Host 'Fix with: clang-format --style=file -i <file>'
        exit 1
    }

    Write-Host ("clang-format clean: {0} files" -f $files.Count)
    exit 0
}
finally {
    Pop-Location
}
