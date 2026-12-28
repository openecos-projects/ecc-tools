"""Read-only ECO validation must agree with insertion without committing it."""

from ecc_tools_bin import ecc_py


def assert_buffer_preflight(action, existing_instance, snapshot_db):
    before = snapshot_db()
    source = action["net_name"]
    pins = ecc_py.net_pin_names(source)
    valid = dict(action, buffer_input_pin_name="A", buffer_output_pin_name="Y")
    for candidate, instance, input_net, output_net, code in (
        (valid, "eco_buf", "eco_in", "eco_out", "OK"),
        (valid, existing_instance, "eco_in", "eco_out", "INSTANCE_EXISTS"),
        (valid, "eco_buf", source, "eco_out", "INPUT_NET_EXISTS"),
        (valid, "eco_buf", "eco_in", source, "OUTPUT_NET_EXISTS"),
        (
            dict(valid, driver_pin_name=action["load_pin_name"]),
            "eco_buf",
            "eco_in",
            "eco_out",
            "INVALID_SOURCE_DRIVER",
        ),
        (
            dict(valid, buffer_output_pin_name="ZZ"),
            "eco_buf",
            "eco_in",
            "eco_out",
            "BUFFER_OUTPUT_PIN_MISMATCH",
        ),
    ):
        result = ecc_py.validate_buffer_insert(candidate, instance, input_net, output_net)
        assert (result["ok"], result["code"]) == (code == "OK", code), result
        assert ecc_py.net_pin_names(source) == pins
    assert snapshot_db() == before
