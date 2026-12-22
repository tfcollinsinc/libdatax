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

import pytest


# Directory containing this test file
TEST_DIR = Path(__file__).resolve().parent
ROOT = TEST_DIR.parents[1]


def _run_pytest_scenario(scenario_code: str, with_xdist: bool = False, require_emu: bool = False) -> tuple[int, str]:
    """Run a pytest scenario in a subprocess and return (exit_code, output).

    The subprocess test file is created physically inside TEST_DIR (tests/python),
    so pytest's normal upward conftest discovery loads tests/python/conftest.py
    (which contains the DATAX_REQUIRE_EMU strict hooks) in both serial and xdist workers.

    Args:
        scenario_code: Python code defining test cases that will skip
        with_xdist: If True, run with pytest -n 2 (bounded, no nested oversubscription)
        require_emu: If True, set DATAX_REQUIRE_EMU=1

    Returns:
        (exit_code, combined_output)
    """
    with tempfile.TemporaryDirectory(dir=TEST_DIR, prefix=".strict-noskip-") as tmpdir:
        tmpdir = Path(tmpdir)

        # Create the test module with the scenario inside TEST_DIR
        test_file = tmpdir / "test_scenario.py"
        test_file.write_text(scenario_code)

        # Run pytest from the project root (ROOT) with the explicit test file path.
        # pytest's normal upward conftest discovery from the file location loads
        # tests/python/conftest.py in both serial and xdist workers.
        env = os.environ.copy()
        if require_emu:
            env["DATAX_REQUIRE_EMU"] = "1"
        else:
            env.pop("DATAX_REQUIRE_EMU", None)

        cmd = [sys.executable, "-m", "pytest", "-q", str(test_file)]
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
    # With strict mode, skip should fail (exit code 1: test failed)
    assert code == 1, f"Expected exit 1 (strict no-skip), got {code}.\nOutput:\n{output}"
    # Check for the exact strict-mode failure text
    assert "DATAX_REQUIRE_EMU=1:" in output, \
        f"Expected exact token 'DATAX_REQUIRE_EMU=1:' in output, got:\n{output}"


def test_runtest_setup_skip_with_strict_mode_fails():
    """Test that runtest-setup-time skips FAIL under DATAX_REQUIRE_EMU=1.

    This uses @pytest.mark.skipif, which skips during runtest setup, not collection.
    """
    scenario = """
import pytest

@pytest.mark.skipif(True, reason="intentional runtest-setup skip")
def test_runtest_setup_skip():
    pass
"""
    code, output = _run_pytest_scenario(scenario, with_xdist=False, require_emu=True)
    # With strict mode, runtest-setup skip should fail (exit code 1: test failed)
    assert code == 1, f"Expected exit 1 (strict no-skip), got {code}.\nOutput:\n{output}"
    # Check for the exact strict-mode failure text
    assert "DATAX_REQUIRE_EMU=1:" in output, \
        f"Expected exact token 'DATAX_REQUIRE_EMU=1:' in output, got:\n{output}"


def test_module_level_collection_skip_with_strict_mode_fails_serial():
    """Test that module-level collection skips FAIL under DATAX_REQUIRE_EMU=1 (serial).

    This uses pytest.skip(..., allow_module_level=True) at module import, which skips
    during collection (not runtest setup). Serial pytest returns exit 2 on collection errors.
    """
    scenario = """
import pytest

pytest.skip("intentional module-level collection skip", allow_module_level=True)

def test_should_be_skipped():
    pass
"""
    code, output = _run_pytest_scenario(scenario, with_xdist=False, require_emu=True)
    # With strict mode and module-level collection skip, serial exit should be 2 (collection error)
    assert code == 2, f"Expected exit 2 (module-level collection skip, serial), got {code}.\nOutput:\n{output}"
    # Check for the exact strict-mode failure text
    assert "DATAX_REQUIRE_EMU=1:" in output, \
        f"Expected exact token 'DATAX_REQUIRE_EMU=1:' in output, got:\n{output}"


def test_module_level_collection_skip_with_strict_mode_fails_xdist():
    """Test that module-level collection skips FAIL under DATAX_REQUIRE_EMU=1 (xdist).

    xdist surfaces collection failures via a nonzero exit (may not be exactly 2).
    """
    scenario = """
import pytest

pytest.skip("intentional module-level collection skip", allow_module_level=True)

def test_should_be_skipped():
    pass
"""
    code, output = _run_pytest_scenario(scenario, with_xdist=True, require_emu=True)
    # With strict mode and module-level collection skip under xdist, exit should be nonzero
    assert code != 0, f"Expected exit nonzero (module-level collection skip, xdist), got {code}.\nOutput:\n{output}"
    # Check for the exact strict-mode failure text
    assert "DATAX_REQUIRE_EMU=1:" in output, \
        f"Expected exact token 'DATAX_REQUIRE_EMU=1:' in output, got:\n{output}"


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
    # With strict mode and xdist, skip should fail (exit code 1: test failed)
    assert code == 1, f"Expected exit 1 (xdist + strict no-skip), got {code}.\nOutput:\n{output}"
    # Verify the exact strict gate text was applied
    assert "DATAX_REQUIRE_EMU=1:" in output, \
        f"Expected exact token 'DATAX_REQUIRE_EMU=1:' in xdist output, got:\n{output}"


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
    # With strict mode and xdist, any skip should fail the entire run (exit code 1)
    assert code == 1, f"Expected exit 1 (xdist multiple workers + strict), got {code}.\nOutput:\n{output}"
    # Verify the exact strict gate text
    assert "DATAX_REQUIRE_EMU=1:" in output, \
        f"Expected exact token 'DATAX_REQUIRE_EMU=1:' in output, got:\n{output}"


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
