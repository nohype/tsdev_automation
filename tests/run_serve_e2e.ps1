<#
.SYNOPSIS
    Runs the serve-mode E2E test (tests/test_serve_e2e.py) directly.

.DESCRIPTION
    TS10 / Plan A (docs/TS10_PLAN_A_elevation_removal.md): nothing in this
    path requires elevation -- the client launches a same-user
    `tsdev_cli serve` broker over a named pipe, so this runner simply invokes
    `uv run pytest tests/test_serve_e2e.py` in the current (non-elevated)
    session. The old Task-Scheduler wrapper existed only to spawn a
    non-elevated child from an elevated parent and is obsolete.

    1. Launches `uv run pytest tests/test_serve_e2e.py` with stdout+stderr
       captured to a run-specific temp file.
    2. Enforces -TimeoutSeconds: on expiry the uv/pytest process tree is
       killed and the runner reports TIMEOUT (exit 21).
    3. Prints the captured output and returns pytest's exit code.

    LOCAL-ONLY BY DESIGN - never runs in CI. .github/workflows/ci.yml runs
    tests/run_regression.ps1 -NoTs (which skips this suite) plus
    `uv run pytest -m "not e2e"`; test_serve_e2e.py is marked e2e AND is
    excluded from default pytest collection (pyproject python_files), so CI
    skips it twice over. It needs a live TradeStation 10.0 install with a
    real warehouse. Do not add it to CI.

.PARAMETER PytestArgs
    Additional pytest arguments (default: "-v --tb=short").

.PARAMETER TimeoutSeconds
    Maximum seconds to wait for the pytest process (default: 330,
    range 90-3600). On expiry the process tree is killed and the runner
    returns exit code 21.

.EXAMPLE
    .\tests\run_serve_e2e.ps1
    .\tests\run_serve_e2e.ps1 -PytestArgs "-v --tb=long -s"
#>
param(
    [ValidateNotNullOrEmpty()]
    [string]$PytestArgs = "-v --tb=short",
    [ValidateRange(90, 3600)]
    [int]$TimeoutSeconds = 330
)

$ErrorActionPreference = 'Stop'
$projectRoot = (Resolve-Path (Join-Path $PSScriptRoot '..')).Path
$tmpDir = Join-Path $projectRoot 'tmp'
if (-not (Test-Path $tmpDir)) { New-Item -ItemType Directory -Path $tmpDir -Force | Out-Null }

# These are runner/infrastructure statuses, not pytest statuses. A real
# pytest result (including a nonzero result) is returned unchanged.
$runnerExitCodeTimeout = 21
$runnerExitCodeRunnerFailure = 25

$runId = [guid]::NewGuid().ToString('N')
$outputFile = Join-Path $tmpDir "serve_e2e_output_$runId.txt"
$stderrFile = Join-Path $tmpDir "serve_e2e_stderr_$runId.txt"
$exitCode = 1
$failureKind = $null

try {
    $uvPath = (Get-Command uv -ErrorAction Stop).Source
    Write-Host "[run_serve_e2e] uv: $uvPath"

    # Launch pytest as a direct child; capture stdout+stderr to run
    # artifacts. -PytestArgs is split on spaces (no quoted-arg support --
    # same surface the old inner-script command line had).
    $proc = Start-Process -FilePath $uvPath `
        -ArgumentList (@('run', 'pytest', 'tests/test_serve_e2e.py') + ($PytestArgs -split ' ')) `
        -WorkingDirectory $projectRoot `
        -RedirectStandardOutput $outputFile `
        -RedirectStandardError $stderrFile `
        -NoNewWindow -PassThru

    if (-not $proc.WaitForExit($TimeoutSeconds * 1000)) {
        $failureKind = 'TIMEOUT'
        $exitCode = $runnerExitCodeTimeout
        Write-Host "[run_serve_e2e] ERROR: TIMEOUT: pytest did not finish within ${TimeoutSeconds}s; killing the process tree."
        try {
            & taskkill /PID $proc.Id /T /F | Out-Null
        } catch {
            Write-Host "[run_serve_e2e] WARNING: taskkill failed: $($_.Exception.Message)"
        }
    }
    else {
        $exitCode = $proc.ExitCode
        if ($exitCode -ne 0) {
            $failureKind = 'PYTEST_FAILURE'
        }
    }

    # Echo captured output for diagnostics.
    if (Test-Path -LiteralPath $outputFile -PathType Leaf) {
        Get-Content -LiteralPath $outputFile | Out-Host
    }
    if (Test-Path -LiteralPath $stderrFile -PathType Leaf) {
        Get-Content -LiteralPath $stderrFile | Out-Host
    }
}
catch {
    if ($null -eq $failureKind) {
        $failureKind = 'RUNNER_FAILURE'
        $exitCode = $runnerExitCodeRunnerFailure
    }
    Write-Host "[run_serve_e2e] ERROR: ${failureKind}: $($_.Exception.Message)"
}
finally {
    foreach ($f in @($outputFile, $stderrFile)) {
        if ($f -and (Test-Path -LiteralPath $f -PathType Leaf)) {
            Remove-Item -LiteralPath $f -Force -ErrorAction SilentlyContinue
        }
    }
}

if ($exitCode -eq 0) {
    Write-Host '[run_serve_e2e] PASS: pytest exited 0 (same-user serve broker, no elevation).'
}
Write-Host "[run_serve_e2e] Exit code: $exitCode"
exit $exitCode
