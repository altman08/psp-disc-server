PYTHON ?= python3

.PHONY: all test test-transfer clean

all:
	$(MAKE) -C src

test: all
	$(PYTHON) tests/test_serve_games.py
	SERVE_GAMES=src/serve_games $(PYTHON) tests/test_serve_games.py

test-transfer: all
	$(PYTHON) tests/test_linux_transfer.py

clean:
	$(MAKE) -C src clean
