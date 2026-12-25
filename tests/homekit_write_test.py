#!/usr/bin/env python3
"""Exercise the production HomeKit characteristic writes with the real JSON parser and generator."""
from pathlib import Path
import subprocess
import tempfile

from slice_support import function


def main() -> None:
    root = Path(__file__).resolve().parent.parent
    hap = root / "third_party/esp-homekit-sdk/components/esp_hap_core"
    http = (hap / "src/esp_hap_ip_services.c").read_text()
    chars = (hap / "src/esp_hap_char.c").read_text()
    extracted = [function(chars, "int hap_char_check_val_constraints(")]
    extracted += [function(http, declaration) for declaration in (
        "static int hap_add_char_val_json(", "static void hap_set_char_report_status(",
        "static void hap_set_char_report_write_response(", "static void remove_escape_char(",
        "static int hap_json_decode_string(", "static int hap_http_handle_set_char(")]
    fixture = (root / "tests/homekit_write_fixture.c").read_text()
    marker = "/* INSERT PRODUCTION FUNCTIONS */"
    assert fixture.count(marker) == 1
    parser, generator, jsmn = (root / f"managed_components/espressif__{name}"
                               for name in ("json_parser", "json_generator", "jsmn"))
    cjson = root / "managed_components/espressif__cjson/cJSON"
    includes = (root / "tests/homekit_fakes", root / "tests/core_fakes", hap / "include", hap / "src/priv_includes",
                parser / "include", generator / "include", jsmn / "include", cjson)
    with tempfile.TemporaryDirectory(prefix="amity-homekit-write-") as directory:
        source = Path(directory) / "homekit_write_test.c"
        executable = Path(directory) / "homekit_write_test"
        source.write_text(fixture.replace(marker, "\n\n".join(extracted)))
        subprocess.run([
            "cc", "-std=gnu11", "-Wall", "-Wextra", "-Werror", "-Wno-sign-compare", "-Wno-deprecated-declarations", "-g",
            "-fsanitize=address,undefined", *(f"-I{path}" for path in includes), str(source),
            str(parser / "src/json_parser.c"), str(generator / "src/json_generator.c"), str(cjson / "cJSON.c"),
            "-o", str(executable),
        ], check=True)
        subprocess.run([str(executable)], check=True)


if __name__ == "__main__":
    main()
