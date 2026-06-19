# MiniChess final tester — runs your LOCKED engine (default config) vs a chosen
# opponent, N games per color, and prints a win/draw/loss tally.

make minichess

# ===== opponent selector: "weak", "strong", or "boss" =====
$OPPONENT = "boss"
$OppMap = @{
    "weak"   = "build/minimax-weak-ubgi.exe"
    "strong" = "build/minimax-strong-ubgi.exe"
    "boss"   = "build/boss-ubgi.exe"
}
# ==========================================================

$me   = "build/minichess-ubgi.exe"
$time = 2000
$N    = 50                      # games per color

if (-not $OppMap.ContainsKey($OPPONENT)) { Write-Host "bad opponent: $OPPONENT" -ForegroundColor Red; exit }
$opp = $OppMap[$OPPONENT]
if (-not (Test-Path $opp)) { Write-Host "opponent not found: $opp" -ForegroundColor Red; exit }

function ResultOf($line){ if($line -like "1/2*"){"draw"}elseif($line -like "1-0*"){"white"}elseif($line -like "0-1*"){"black"}else{"?"} }

Write-Host "==================== $OPPONENT  (N=$N per color) ====================" -ForegroundColor Cyan

# my engine = WHITE
$w=0; $d=0; $l=0
for ($i=1; $i -le $N; $i++) {
    $raw = (python -m cli.cli --white $me --black $opp --white-algo pvs --games 1 --time $time --quiet 2>&1 |
            Select-String "Result:") -replace '.*Result:\s*',''
    switch (ResultOf $raw) { "white" {$w++} "black" {$l++} "draw" {$d++} }
    Write-Host ("  WHITE game {0,2}: {1}" -f $i, $raw)
}
Write-Host ("  WHITE -> win=$w draw=$d loss=$l   (non-loss $($w+$d)/$N)") -ForegroundColor Yellow

# my engine = BLACK
$w2=0; $d2=0; $l2=0
for ($i=1; $i -le $N; $i++) {
    $raw = (python -m cli.cli --white $opp --black $me --black-algo pvs --games 1 --time $time --quiet 2>&1 |
            Select-String "Result:") -replace '.*Result:\s*',''
    switch (ResultOf $raw) { "black" {$w2++} "white" {$l2++} "draw" {$d2++} }
    Write-Host ("  BLACK game {0,2}: {1}" -f $i, $raw)
}
Write-Host ("  BLACK -> win=$w2 draw=$d2 loss=$l2   (non-loss $($w2+$d2)/$N)") -ForegroundColor Yellow

Write-Host "====================================================================" -ForegroundColor Cyan
Write-Host ("SUMMARY vs $OPPONENT  ->  White: ${w}W ${d}D ${l}L   |   Black: ${w2}W ${d2}D ${l2}L") -ForegroundColor Green
