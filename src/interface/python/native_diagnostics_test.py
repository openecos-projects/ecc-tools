"""Exercise crash handling, typed failures and results with the real extension."""

import os
import sys
import tempfile
from pathlib import Path


def main(module_dir):
    sys.path.insert(0, str(Path(module_dir).resolve()))
    import ecc_py as ecc

    for key in (
        "ECC_LOGGER_THROW_ON_ERROR",
        "ECOS_CRASH_RAW_PATH",
        "ECOS_ATTEMPT_ID",
        "ECOS_TOOL_RESULT_PATH",
        "ECOS_TOOL_RESULT_DIR_FD",
        "ECOS_INVOCATION_ID",
        "ECOS_PASS_ID",
    ):
        os.environ.pop(key, None)
    fixture = Path(__file__).resolve().parents[3] / "test/native/fixtures/ilvs-ecc-py"
    db = ecc.eccdb.open_lef_def(
        [fixture / "tech.lef", fixture / "cells.lef"], fixture / "design.def"
    )

    def expect(code, function, *args, **kwargs):
        try:
            function(*args, **kwargs)
        except ecc.NativeToolError as error:
            assert isinstance(error, RuntimeError)
            if code == "input.invalid_argument":
                assert isinstance(error, ecc.NativeArgumentError)
                assert isinstance(error, ValueError)
            assert error.canonical_code == error.rule_id == code, vars(error)
            assert error.operation == error.substage == function.__name__, vars(error)
            assert error.message == str(error) and 0 < len(error.message.encode()) <= 512
            return error
        raise AssertionError(f"{function.__name__} did not raise NativeToolError")

    try:
        db.run_sta(bogus=True)
    except TypeError:
        pass
    else:
        raise AssertionError("accepted an invalid keyword")

    assert ecc.install_crash_handler(disable_core=False)
    read_fd, write_fd = os.pipe2(os.O_NONBLOCK)
    try:
        assert not ecc.install_crash_handler_fd(pipe_fd=read_fd, disable_core=False)
        assert ecc.install_crash_handler_fd(pipe_fd=write_fd, disable_core=False)
        ecc.set_crash_stage_id(42)
    finally:
        os.close(read_fd)
        os.close(write_fd)

    expect("input.invalid_argument", db.run_pw)
    expect("input.invalid_argument", db.run_tool, "unknown")
    expect("input.invalid_argument", db.run_fp)
    expect("input.invalid_argument", db.run_emir, options={"supply_ground_nets": []})
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        expect("artifact.missing", db.run_sta, root / ("界" * 300))
        expect("artifact.missing", db.run_sta, root / os.fsdecode(b"\xff" * 250))
        invalid = root / "invalid.json"
        invalid.write_text("{")
        assert not ecc.install_crash_handler(str(invalid), disable_core=False)
        result = root / "tool-result.v1.json"

        def check_worker_calls(mode):
            expect("artifact.corrupt_or_stale", db.run_sta, invalid)
            assert not result.exists()
            for run in range(2):
                options = dict(
                    reference_verilog=str(fixture / "reference.v"),
                    top_module="top",
                    temp_directory_path=str(root / f"lvs-{mode}-{run}"),
                    thread_number=2,
                )
                assert db.run_lvs(options=options) is None
                assert not result.exists()

        os.environ["ECOS_TOOL_RESULT_PATH"] = str(result)
        check_worker_calls("path")
        directory = os.open(root, os.O_RDONLY | os.O_DIRECTORY)
        try:
            os.environ.update(
                ECOS_ATTEMPT_ID="attempt",
                ECOS_INVOCATION_ID="invocation",
                ECOS_TOOL_RESULT_DIR_FD=str(directory),
                ECOS_PASS_ID="lvs",
            )
            check_worker_calls("managed")
            del os.environ["ECOS_TOOL_RESULT_PATH"]
            check_worker_calls("fd")
        finally:
            os.close(directory)
    print("Native diagnostics checks passed")


if __name__ == "__main__":
    main(sys.argv[1])
