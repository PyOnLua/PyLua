#!/usr/bin/env python3
"""Run the .pyl suite with a hard 180 s wall-clock limit.

Usage: python tools/run_suite_180.py [tests/suite]
Exit codes: 0 = suite passed, 1 = suite failed, 124 = timed out (child killed).
"""
import subprocess
import sys
import time

suite = sys.argv[1] if len(sys.argv) > 1 else "tests/suite"
limit = 180.0
t0 = time.time()
try:
    p = subprocess.run(["build/pylua", "--test-suite", suite], timeout=limit)
    print("suite finished in %.1fs" % (time.time() - t0))
    sys.exit(p.returncode)
except subprocess.TimeoutExpired:
    print("TIMEOUT: %s exceeded %.0fs; child terminated" % (suite, limit))
    sys.exit(124)
