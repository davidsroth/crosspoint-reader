"""
PlatformIO post: script: gate NimBLE's handling of SMP Pair Requests for the phone companion.

A Pair Request from a bonded address makes NimBLE-Arduino delete that bond, and a Just Works
pairing stores keys before the application is told. The application can refuse neither, so
ble_sm.c gets a gate variable that src/network/BleCompanion.cpp sets. A companion build without
this patch fails to link.

The checks follow patch_sdfat.py: this environment's copy of NimBLE-Arduino 2.5.1, hashing to the
reviewed upstream or patched bytes. Anything else fails the build.
"""

import hashlib
from pathlib import Path

VERSION = "version=2.5.1"
TARGET = "src/nimble/nimble/host/src/ble_sm.c"
UPSTREAM = "f88810ae6fcdf1f499efcb1471b18b36a154e7cd67dd45145b70bd4822d120da"
PATCHED = "be3fcd71c3c6f164ce70e588b3acffb552860ba65f985ccb7252709ec25a98c7"

FUNCTION = (
    b'static void\n'
    b'ble_sm_pair_req_rx(uint16_t conn_handle, struct os_mbuf **om,\n'
    b'                   struct ble_sm_result *res)\n'
    b'{\n'
)
DECLARATION = (
    b'/* CrossPoint (scripts/patch_nimble_pairing.py): which Pair Requests a peripheral takes.\n'
    b' * 0 = all, 1 = none, 2 = passkey entry only. */\n'
    b'volatile uint8_t ble_sm_pair_req_gate;\n'
    b'\n'
)
ANCHOR = (
    b'    req = (struct ble_sm_pair_cmd *)(*om)->om_data;\n'
)
GATE = (
    b'\n'
    b'    /* Before any bond is read, deleted or written for this peer. */\n'
    b'    if (ble_sm_pair_req_gate == 1 ||\n'
    b'        (ble_sm_pair_req_gate == 2 &&\n'
    b'         (req->oob_data_flag != 0 ||\n'
    b'          (req->io_cap != BLE_HS_IO_KEYBOARD_ONLY && req->io_cap != BLE_HS_IO_KEYBOARD_DISPLAY)))) {\n'
    b'        res->sm_err = BLE_SM_ERR_PAIR_NOT_SUPP;\n'
    b'        res->app_status = BLE_HS_SM_US_ERR(BLE_SM_ERR_PAIR_NOT_SUPP);\n'
    b'        return;\n'
    b'    }\n'
)


def patch_library(dependency):
    if VERSION not in (dependency / "library.properties").read_text().splitlines():
        raise RuntimeError("The NimBLE pairing patch requires " + VERSION)
    target = dependency / TARGET
    source = target.read_bytes()
    current = hashlib.sha256(source).hexdigest()
    if current == PATCHED:
        return
    if current != UPSTREAM:
        raise RuntimeError("Unrecognized NimBLE-Arduino source: " + TARGET)
    result = source.replace(FUNCTION, DECLARATION + FUNCTION, 1).replace(ANCHOR, ANCHOR + GATE, 1)
    if hashlib.sha256(result).hexdigest() != PATCHED:
        raise RuntimeError("Unexpected patched NimBLE-Arduino source: " + TARGET)
    target.write_bytes(result)
    print("Patched NimBLE-Arduino ble_sm.c: pairing gate")


def patch_selected_dependency(env):
    # PioArduino's SDK-only pass builds no libraries.
    if env.get("ARDUINO_LIB_COMPILE_FLAG") == "Build":
        return
    patch_library((Path(env.subst("$PROJECT_LIBDEPS_DIR")) / env["PIOENV"] / "NimBLE-Arduino").resolve())


if "Import" in globals():
    Import("env")  # noqa: F821 -- supplied by SCons
    patch_selected_dependency(env)  # noqa: F821
