# MiniChess tester — runs your DEFAULT engine (per-color QDepth is baked in)
# against every level: Weak -> Strong -> Boss, N games per color, with tallies.

# make minichess

$me   = "build/minichess-ubgi.exe"
$time = 2000
$N    = 1                       # games per color, per opponent

# levels, easiest -> hardest
$Levels = [ordered]@{
    # "Weak MiniMax"   = "build/minimax-weak-ubgi.exe"
    # "Strong MiniMax" = "build/minimax-strong-ubgi.exe"
    "Boss"           = "build/boss-ubgi.exe"
}

function ResultOf($line){ if($line -like "1/2*"){"draw"}elseif($line -like "1-0*"){"white"}elseif($line -like "0-1*"){"black"}else{"?"} }

foreach ($name in $Levels.Keys) {
    $opp = $Levels[$name]
    Write-Host "==================== $name (N=$N) ====================" -ForegroundColor Cyan
    if (-not (Test-Path $opp)) { Write-Host "  [skip] not found: $opp" -ForegroundColor Yellow; continue }

    # my engine = WHITE
    $w=0; $d=0; $l=0
    for ($i=1; $i -le $N; $i++) {
        $raw = (python -m cli.cli --white $me --black $opp --white-algo pvs --games 1 --time $time --quiet 2>&1 |
                Select-String "Result:") -replace '.*Result:\s*',''
        switch (ResultOf $raw) { "white" {$w++} "black" {$l++} "draw" {$d++} }
    }
    Write-Host ("  WHITE -> win=$w draw=$d loss=$l   (non-loss $($w+$d)/$N)") -ForegroundColor Yellow

    # my engine = BLACK
    $w2=0; $d2=0; $l2=0
    for ($i=1; $i -le $N; $i++) {
        $raw = (python -m cli.cli --white $opp --black $me --black-algo pvs --games 1 --time $time --quiet 2>&1 |
                Select-String "Result:") -replace '.*Result:\s*',''
        switch (ResultOf $raw) { "black" {$w2++} "white" {$l2++} "draw" {$d2++} }
    }
    Write-Host ("  BLACK -> win=$w2 draw=$d2 loss=$l2   (non-loss $($w2+$d2)/$N)") -ForegroundColor Yellow
    Write-Host ("  SUMMARY $name  ->  White: ${w}W ${d}D ${l}L | Black: ${w2}W ${d2}D ${l2}L") -ForegroundColor Green
}
