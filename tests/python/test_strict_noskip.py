# SPDX-License-Identifier: MIT
"""Negative test: Verify DATAX_REQUIRE_EMU=1 strict no-skip enforcement works under xdist.

This module runs deliberate skip scenarios in sub-invoked pytest processes and verifies
the outer run FAILS (non-zero exit) when DATAX_REQUIRE_EMU=1 is set, confirming both
pytest_runtest_makereport and pytest_make_collect_report hooks work across xdist workers.
"""

import os
import subprocess
import sys
import tempfile
from pathlib import Path


# Directory containing this test file
TEST_DIR = Path(__file__).resolve().parent
ROOT = TEST_DIR.parents[1]


def _run_pytest_scenario(scenario_code: str, with_xdist: bool = False, require_emu: bool = False) -> tuple[int, str]:
    """Run a pytest scenario in a subprocess and return (exit_code, output).

    The subprocess is run from the project root with --confcutdir set to the
    project root, ensuring it loads the real project conftest.py (which contains
    the DATAX_REQUIRE_EMU strict hooks), not a temp conftest.

    Args:
        scenario_code: Python code defining test cases that will skip
        with_xdist: If True, run with pytest -n 2 (bounded, no nested oversubscription)
        require_emu: If True, set DATAX_REQUIRE_EMU=1

    Returns:
        (exit_code, combined_output)
    """
    with tempfile.TemporaryDirectory() as tmpdir:
        tmpdir = Path(tmpdir)

        # Create the test module with the scenario
        test_file = tmpdir / "test_scenario.py"
        test_file.write_text(scenario_code)

        # Run pytest from the project root (ROOT) with explicit --confcutdir
        # so pytest finds the project's conftest.py and loads the strict hooks.
        env = os.environ.copy()
        if require_emu:
            env["DATAX_REQUIRE_EMU"] = "1"
        else:
            env.pop("DATAX_REQUIRE_EMU", None)

        cmd = [sys.executable, "-m", "pytest", "-q", "--confcutdir", str(TEST_DIR), str(test_file)]
        if with_xdist:
            cmd.extend(["-n", "2"])

        result = subprocess.run(cmd, cwd=str(ROOT), env=env,
                               capture_output=True, text=True)
        output = result.stdout + result.stderr
        return result.returncode, output


def test_runtime_skip_without_strict_mode():
    """Test that runtime skips pass without DATAX_REQUIRE_EMU=1."""
    scenario = """
import pytest

def test_runtime_skip():
    pytest.skip("intentional skip")
"""
    code, output = _run_pytest_scenario(scenario, with_xdist=False, require_emu=False)
    # Without strict mode, skip should pass (skips are OK)
    assert code == 0, f"Expected exit 0 (skips allowed without strict), got {code}.\nOutput:\n{output}"


def test_runtime_skip_with_strict_mode_fails():
    """Test that runtime skips FAIL under DATAX_REQUIRE_EMU=1."""
    scenario = """
import pytest

def test_runtime_skip():
    pytest.skip("intentional skip")
"""
    code, output = _run_pytest_scenario(scenario, with_xdist=False, require_emu=True)
    # With strict mode, skip should fail
    assert code != 0, f"Expected exit non-zero (strict no-skip), got {code}.\nOutput:\n{output}"
    # Check for the specific strict-mode failure indication
    assert "DATAX_REQUIRE_EMU=1" in output or ("skip" in output.lower() and "failed" in output.lower()), \
        f"Expected DATAX_REQUIRE_EMU strict-mode token in output, got:\n{output}"


def test_collection_skip_with_strict_mode_fails():
    """Test that collection-time skips FAIL under DATAX_REQUIRE_EMU=1."""
    scenario = """
import pytest
import sys

@pytest.mark.skipif(True, reason="intentional collection-time skip")
def test_collection_skip():
    pass
"""
    code, output = _run_pytest_scenario(scenario, with_xdist=False, require_emu=True)
    # With strict mode, collection-time skip should fail
    assert code != 0, f"Expected exit non-zero (strict no-skip), got {code}.\nOutput:\n{output}"
    # Check for the specific strict-mode failure indication
    assert "DATAX_REQUIRE_EMU=1" in output or ("skip" in output.lower() and "failed" in output.lower()), \
        f"Expected DATAX_REQUIRE_EMU strict-mode token in output, got:\n{output}"


def test_xdist_worker_skip_with_strict_mode_fails():
    """Test that runtime skips FAIL under xdist + DATAX_REQUIRE_EMU=1.

    This verifies the pytest_runtest_makereport hook works across xdist workers.
    """
    scenario = """
import pytest

def test_xdist_worker_skip():
    # This runs in an xdist worker; the hook should still catch it
    pytest.skip("intentional skip in worker")
"""
    code, output = _run_pytest_scenario(scenario, with_xdist=True, require_emu=True)
    # With strict mode and xdist, skip should fail in the worker
    assert code != 0, f"Expected exit non-zero (xdist + strict no-skip), got {code}.\nOutput:\n{output}"
    # Verify the strict gate was applied
    assert "DATAX_REQUIRE_EMU=1" in output or ("skip" in output.lower() and "failed" in output.lower()), \
        f"Expected DATAX_REQUIRE_EMU strict-mode token in xdist output, got:\n{output}"


def test_xdist_multiple_workers_strict_mode():
    """Test that strict no-skip works across multiple xdist workers."""
    # Scenario with skips in different "tests" to distribute across workers
    scenario = """
import pytest

def test_worker_1_skip():
    pytest.skip("skip in worker 1")

def test_worker_2_skip():
    pytest.skip("skip in worker 2")

def test_worker_3():
    # This one passes
    assert True
"""
    code, output = _run_pytest_scenario(scenario, with_xdist=True, require_emu=True)
    # With strict mode and xdist, any skip should fail the entire run
    assert code != 0, f"Expected exit non-zero (xdist multiple workers + strict), got {code}.\nOutput:\n{output}"


def test_strict_mode_allows_xfail():
    """Test that xfail is not converted to failure (only skips are)."""
    scenario = """
import pytest

@pytest.mark.xfail
def test_expected_to_fail():
    # xfail is not a skip; strict mode shouldn't affect it
    assert False

def test_normal_pass():
    assert True
"""
    code, output = _run_pytest_scenario(scenario, with_xdist=False, require_emu=True)
    # With strict mode, xfail should still work (it's not a skip)
    # We expect 1 xfail and 1 pass (overall exit 0)
    assert code == 0, f"Expected exit 0 (xfail is not a skip), got {code}.\nOutput:\n{output}"


if __name__ == "__main__":
    # Run under pytest normally
    pytest.main([__file__, "-v"])
