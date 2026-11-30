#!/usr/bin/env python3
"""Build and run the production C2 meter task with a deterministic host UART."""
import argparse
import os
from pathlib import Path
import shlex
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
SDK_HEADERS = (
    "sdkconfig.h", "esp_err.h", "esp_timer.h",
    "freertos/FreeRTOS.h", "freertos/task.h", "freertos/queue.h",
    "soc/uart_reg.h", "soc/soc.h", "driver/gpio.h", "driver/spi_common.h",
    "driver/uart.h",
)
CASES = ["clean", "drop", "checksum", "mismatch", "fifo", "ring-error",
         "budget", "liveness"]
CASES += [f"{fault}:{position}" for fault in ("late", "partial")
          for position in range(1, 16)]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--meter-source", type=Path,
                        default=ROOT / "components/dp_meter",
                        help="directory containing meter C sources for negative controls")
    parser.add_argument("cases", nargs="*", help="run only these named cases")
    args = parser.parse_args()
    cases = args.cases or CASES
    if any(case not in CASES for case in cases):
        parser.error("unknown scenario")

    with tempfile.TemporaryDirectory(prefix="dp-meter-task-") as tmp:
        build = Path(tmp)
        for name in SDK_HEADERS:
            wrapper = build / name
            wrapper.parent.mkdir(parents=True, exist_ok=True)
            wrapper.write_text('#include "meter_task_sdk.h"\n', encoding="ascii")

        def pkg_config(option):
            return shlex.split(subprocess.check_output(
                ["pkg-config", option, "libcjson"], text=True))

        exe = build / "test_meter_task"
        subprocess.run([
            *shlex.split(os.environ.get("CC", "cc")),
            "-std=c11", "-Wall", "-Wextra", "-Werror", "-pedantic",
            "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
            "-fno-omit-frame-pointer",
            "-I", str(build), "-I", str(ROOT / "tests/meter_task"),
            "-I", str(ROOT / "components/dp_meter/include"),
            "-I", str(ROOT / "components/dp_board/include"),
            "-I", str(ROOT / "components/dp_portal/include"),
            *pkg_config("--cflags"),
            str(args.meter_source / "dp_meter.c"),
            str(args.meter_source / "dp_meter_protocol.c"),
            str(ROOT / "components/dp_portal/dp_meter_json.c"),
            str(ROOT / "tests/meter_task/test_meter_task.c"),
            *pkg_config("--libs"), "-o", str(exe),
        ], check=True, timeout=30)
        for case in cases:
            print(f"meter task: {case}", flush=True)
            subprocess.run([str(exe), case], check=True, timeout=5)
        print(f"{len(cases)} meter-task scenarios passed")


if __name__ == "__main__":
    main()
