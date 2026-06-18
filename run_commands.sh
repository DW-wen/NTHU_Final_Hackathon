# Weak MiniMax
python -m cli.cli --white build/minichess-ubgi.exe --black build/minimax-weak-ubgi.exe --white-algo pvs --games 1 --time 2000 --quiet
python -m cli.cli --white build/minimax-weak-ubgi.exe --black build/minichess-ubgi.exe --black-algo pvs --games 1 --time 2000 --quiet

# Strong MiniMax
python -m cli.cli --white build/minichess-ubgi.exe --black build/minimax-strong-ubgi.exe --white-algo pvs --games 1 --time 2000 --quiet
python -m cli.cli --white build/minimax-strong-ubgi.exe --black build/minichess-ubgi.exe --black-algo pvs --games 1 --time 2000 --quiet

# AlphaBeta baseline
python -m cli.cli --white build/minichess-ubgi.exe --black build/alphabeta-ubgi.exe --white-algo pvs --games 1 --time 2000 --quiet
python -m cli.cli --white build/alphabeta-ubgi.exe --black build/minichess-ubgi.exe --black-algo pvs --games 1 --time 2000 --quiet

# PVS baseline
python -m cli.cli --white build/minichess-ubgi.exe --black build/pvs-ubgi.exe --white-algo pvs --games 1 --time 2000 --quiet
python -m cli.cli --white build/pvs-ubgi.exe --black build/minichess-ubgi.exe --black-algo pvs --games 1 --time 2000 --quiet

# Boss
python -m cli.cli --white build/minichess-ubgi.exe --black build/boss-ubgi.exe --white-algo pvs --games 1 --time 2000 --quiet
python -m cli.cli --white build/boss-ubgi.exe --black build/minichess-ubgi.exe --black-algo pvs --games 1 --time 2000 --quiet