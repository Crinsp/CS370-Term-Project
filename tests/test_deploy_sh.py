"""Thin wrapper so `python -m unittest discover -s tests` runs
tests/deploy_sh_test.sh (deploy.sh's VERSION bookkeeping), same
pattern as test_durability_cycle_sh.py. The assertions live in the bash
script; a failure here carries its output.
"""
import subprocess
import unittest
from pathlib import Path

SCRIPT = Path(__file__).resolve().parent / "deploy_sh_test.sh"


class DeployShTests(unittest.TestCase):
    def test_deploy_sh(self):
        result = subprocess.run(
            ["bash", str(SCRIPT)], capture_output=True, text=True, timeout=60
        )
        self.assertEqual(
            result.returncode, 0,
            f"{SCRIPT.name} failed (exit {result.returncode}):\n{result.stdout}\n{result.stderr}",
        )


if __name__ == "__main__":
    unittest.main()
