"""Exercise crash handling, typed failures and results with the real extension."""

import json
import os
import sys
import tempfile
from pathlib import Path


def main(module_dir):
    sys.path.insert(0, str(Path(module_dir).resolve()))
    import ecc_py as ecc

    for key in (
        "ECC_LOGGER_THROW_ON_ERROR",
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

    read_fd, write_fd = os.pipe2(os.O_NONBLOCK)
    try:
        assert not ecc.install_crash_handler_fd(pipe_fd=read_fd, disable_core=False)
        assert ecc.install_crash_handler_fd(pipe_fd=write_fd, disable_core=False)
        ecc.set_crash_stage_id(42)
    finally:
        os.close(read_fd)
        os.close(write_fd)

    assert isinstance(expect("input.invalid_argument", db.run_pw), ValueError)
    expect("input.invalid_argument", db.run_tool, "unknown")
    expect("input.invalid_argument", db.run_fp)
    expect("input.invalid_argument", db.run_emir, options={"supply_ground_nets": []})
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        expect("artifact.missing", db.run_sta, root / ("界" * 300))
        expect("artifact.missing", db.run_sta, root / os.fsdecode(b"\xff" * 250))
        invalid = root / "invalid.json"
        invalid.write_text("{")
        os.environ["ECOS_TOOL_RESULT_PATH"] = str(root / "failed.json")
        expect("artifact.corrupt_or_stale", db.run_sta, invalid)
        failure = json.loads((root / "failed.json").read_text())
        assert failure["status"] == "failed"
        assert failure["observations"][0]["rule_id"] == "artifact.corrupt_or_stale"

        directory = os.open(root, os.O_RDONLY | os.O_DIRECTORY)
        try:
            os.environ.update(
                ECOS_ATTEMPT_ID="attempt",
                ECOS_INVOCATION_ID="invocation",
                ECOS_TOOL_RESULT_DIR_FD=str(directory),
                ECOS_PASS_ID="lvs",
            )
            options = dict(
                reference_verilog=str(fixture / "reference.v"),
                top_module="top",
                temp_directory_path=str(root / "lvs"),
                thread_number=2,
            )
            assert db.run_lvs(options=options) is None
            result = json.loads((root / "tool-result.v1.json").read_text())
            assert result == dict(
                schema_version=1,
                tool_id="ecc",
                attempt_id="attempt",
                invocation_id="invocation",
                pass_id="lvs",
                status="ok",
                observations=[],
                artifacts=[],
            )
        finally:
            os.close(directory)
    print("Native diagnostics checks passed")


if __name__ == "__main__":
    main(sys.argv[1])
