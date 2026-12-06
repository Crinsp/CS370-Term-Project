"""Thin wrapper so `python -m unittest discover -s tests` (CLAUDE.md's
documented test command) actually runs tests/durability_cycle_test.sh,
rather than that bash script only ever running when someone remembers to
invoke it by hand (#34 review: "not run by the documented test command").
The real assertions live in the bash script itself -- this just shells
out to it and surfaces a failure as a normal test failure, with its
output attached so a CI log shows the real reason, not just a bare
nonzero exit.
"""
import subprocess
import unittest
from pathlib import Path

SCRIPT = Path(__file__).resolve().parent / "durability_cycle_test.sh"


class DurabilityCycleShTests(unittest.TestCase):
    def test_state_machine(self):
        result = subprocess.run(
            ["bash", str(SCRIPT)], capture_output=True, text=True, timeout=60
        )
        self.assertEqual(
            result.returncode, 0,
            f"{SCRIPT.name} failed (exit {result.returncode}):\n{result.stdout}\n{result.stderr}",
        )


if __name__ == "__main__":
    unittest.main()
