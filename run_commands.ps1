# MiniChess QDepth sweep (PowerShell)
# Finds the QDepth that beats/draws the chosen opponent on BOTH colors.
# Games are ~deterministic under time control, so few games per setting is fine.

make minichess

# ===== opponent selector =====
# Choose one: "weak", "strong", or "boss"
$OPPONENT = "boss"

$OppMap = @{
    "weak"   = "build/minimax-weak-ubgi.exe"
    "strong" = "build/minimax-strong-ubgi.exe"
    "boss"   = "build/boss-ubgi.exe"
}
# =============================

$me   = "build/minichess-ubgi.exe"
$time = 2000
$N    = 1                       # games per (QDepth, color); raise if you want a bigger sample
$QDepths = 10        # <-- QDepth values to try

if (-not $OppMap.ContainsKey($OPPONENT)) {
    Write-Host "Unknown opponent '$OPPONENT'. Pick one of: $($OppMap.Keys -join ', ')" -ForegroundColor Red; exit
}
$opp = $OppMap[$OPPONENT]
if (-not (Test-Path $opp)) { Write-Host "opponent not found: $opp" -ForegroundColor Red; exit }

function ResultOf($line) {
    if     ($line -like "1/2*") { return "draw" }
    elseif ($line -like "1-0*") { return "white" }
    elseif ($line -like "0-1*") { return "black" }
    else                        { return "?" }
}

Write-Host "==================== $OPPONENT QDepth sweep ====================" -ForegroundColor Cyan
Write-Host ("{0,-8} {1,-20} {2}" -f "QDepth", "White (me)", "Black (me)") -ForegroundColor Gray

foreach ($q in $QDepths) {
    # my engine = WHITE
    $w=0; $d=0; $l=0
    for ($i=1; $i -le $N; $i++) {
        $raw = (python -m cli.cli --white $me --black $opp --white-algo pvs --white-param QDepth=$q --games 1 --time $time --quiet 2>&1 |
                Select-String "Result:") -replace '.*Result:\s*',''
        switch (ResultOf $raw) { "white" {$w++} "black" {$l++} "draw" {$d++} }
    }
    # my engine = BLACK
    $w2=0; $d2=0; $l2=0
    for ($i=1; $i -le $N; $i++) {
        $raw = (python -m cli.cli --white $opp --black $me --black-algo pvs --black-param QDepth=$q --games 1 --time $time --quiet 2>&1 |
                Select-String "Result:") -replace '.*Result:\s*',''
        switch (ResultOf $raw) { "black" {$w2++} "white" {$l2++} "draw" {$d2++} }
    }

    $whiteStr = "${w}W ${d}D ${l}L"
    $blackStr = "${w2}W ${d2}D ${l2}L"
    # green if this QDepth never loses on either color (a passing candidate)
    $color = if (($l -eq 0) -and ($l2 -eq 0)) { "Green" } else { "White" }
    Write-Host ("{0,-8} {1,-20} {2}" -f $q, $whiteStr, $blackStr) -ForegroundColor $color
}

Write-Host "==========================================================" -ForegroundColor Cyan
Write-Host "Pick a green row (no losses either color, ideally with a win). Tell me the QDepth and I'll set it as default." -ForegroundColor Yellow
