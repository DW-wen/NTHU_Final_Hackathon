# MiniChess baseline test runner (PowerShell)
# Your engine = build/minichess-ubgi.exe (pvs). Each opponent: White then Black.
# 2 seconds per move (new benchmark default).

# make minichess 

$me   = "build/minichess-ubgi.exe"
$time = 2000

# name -> opponent binary
$opponents = [ordered]@{
    # "Weak MiniMax"      = "build/minimax-weak-ubgi.exe"
    # "Strong MiniMax"    = "build/minimax-strong-ubgi.exe"
    "Boss"              = "build/boss-ubgi.exe"
}

foreach ($name in $opponents.Keys) {
    $opp = $opponents[$name]
    Write-Host "==================== $name ====================" -ForegroundColor Cyan

    if (-not (Test-Path $opp)) {
        Write-Host "  [skip] opponent binary not found: $opp" -ForegroundColor Yellow
        continue
    }

    Write-Host "-- my engine = WHITE" -ForegroundColor Green
    python -m cli.cli --white $me --black $opp --white-algo pvs --games 1 --time $time --quiet

    Write-Host "-- my engine = BLACK" -ForegroundColor Green
    python -m cli.cli --white $opp --black $me --black-algo pvs --games 1 --time $time --quiet
}