"""Exercise the real extension without a design or a PDK."""

import os
from pathlib import Path
import sys
import tempfile


def main(module_dir):
    sys.path.insert(0, str(Path(module_dir).resolve()))
    import ecc_py as ecc

    # Even without a host environment override, a binding must never exit Python.
    os.environ.pop("ECC_LOGGER_THROW_ON_ERROR", None)
    checks = 0

    def expect(code, function, *args, **kwargs):
        nonlocal checks
        try:
            function(*args, **kwargs)
        except ecc.NativeToolError as error:
            assert isinstance(error, RuntimeError)
            assert error.canonical_code == error.rule_id == code, vars(error)
            assert error.operation == error.substage == function.__name__, vars(error)
            assert error.message == str(error) and 0 < len(error.message.encode()) <= 512
            checks += 1
            return error
        raise AssertionError(f"{function.__name__} did not raise NativeToolError")

    def check_signature(function, *args, **kwargs):
        nonlocal checks
        try:
            function(*args, **kwargs)
        except TypeError:
            checks += 1
            return
        raise AssertionError(f"{function.__name__} accepted an invalid call")

    check_signature(ecc.run_pw, "windowed", 2.0)
    check_signature(ecc.init_emir, "power", ["supply.ploc"])
    check_signature(ecc.run_macro_placement, "extra")
    read_fd, write_fd = os.pipe()
    try:
        assert not ecc.install_crash_handler_fd(pipe_fd=read_fd, disable_core=False)
    finally:
        os.close(read_fd)
        os.close(write_fd)

    assert isinstance(expect("input.invalid_argument", ecc.run_pw, "invalid"), ValueError)
    assert isinstance(expect("input.invalid_argument", ecc.run_pw, "windowed", window_ns=0), ValueError)
    expect("ecc_tools.logger_error", ecc.run_pw)
    expect("ecc_tools.logger_error", ecc.run_macro_placement)
    assert ecc.destroy_fp()
    expect("sta.corner_failed", ecc.run_sta)
    expect("input.invalid_argument", ecc.init_sta, config_dict={"-output_sdf": "invalid"})
    expect("tool.unclassified_failure", ecc.run_emir)

    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        missing = root / "missing"
        for init in (ecc.init_pw, ecc.init_sta, ecc.init_fp):
            expect("artifact.missing", init, missing)
        assert ecc.destroy_fp()
        long_path = root / ("界" * 300)
        expect("artifact.missing", ecc.init_pw, long_path)
        expect("artifact.missing", ecc.init_pw, root / os.fsdecode(b"\xff" * 250))
        invalid = root / "invalid.json"
        invalid.write_text("{")
        for init in (ecc.init_pw, ecc.init_sta, ecc.init_fp):
            expect("artifact.corrupt_or_stale", init, invalid)
        assert ecc.destroy_fp()

        options = dict(power=invalid, technology_file_path=invalid, ploc_files=[invalid])
        expect("pdk.tech_file_missing", ecc.init_emir, invalid)
        expect("pdk.tech_file_missing", ecc.init_emir, **dict(options, technology_file_path=missing))
        expect("artifact.missing", ecc.init_emir, **dict(options, power=missing))
        expect("artifact.missing", ecc.init_emir, **dict(options, ploc_files=[]))
        expect("artifact.missing", ecc.init_emir, **dict(options, ploc_files=[invalid, missing]))
        expect("input.invalid_argument", ecc.init_emir, **options, thread_number=0)
        expect("input.invalid_argument", ecc.init_emir, **options, ir_solver="invalid")
        expect("artifact.corrupt_or_stale", ecc.init_emir, **options)
        assert ecc.destroy_emir()

    print(f"{checks}/{checks} binding checks passed")


if __name__ == "__main__":
    main(sys.argv[1])
