# ROV firmware and pilot console

The source covers the two-controller setup shown in the [ROV build log](https://matthewsakhno.com/engineering-a-modular-autonomous-underwater-vehicle/). The ordinary ESP32 runs the vehicle controller and Ethernet interface. The ESP32-CAM captures JPEG frames and serves them to the controller over SPI.

| Directory | Source |
| --- | --- |
| [AUV_Integrated](AUV_Integrated/) | Ordinary ESP32 controller, matching the recorded AUV-OPERATING-1.9 source. Includes telemetry, camera transport, leak-stop handling and Ethernet recovery. |
| [AUV_CameraSPI](AUV_CameraSPI/) | AUV-CAMERA-SPI-0.1-BENCH camera firmware used with the same two-board setup. |
| [AUV_CameraBridge](AUV_CameraBridge/CameraProtocol.h) | Shared camera protocol header imported by the integrated controller. |
| [libraries](libraries/) | The project's AuvLink and AuvCameraLink libraries. |
| [dashboard](dashboard/) | Local Python server and browser UI, with separate piloting and commissioning views. |
| [tests](tests/) | Existing host-only tests for framing, dashboard behavior and browser controls. |

The source uses the hardware and dedicated tether subnet defined for this prototype. The dashboard starts a server on loopback. `--camera` selects the controller's address when the host is on the tether. The project publications contain the bench and pool-test context.

## Build the sketches

From this directory, compile with Arduino-ESP32 3.3.11 and the included libraries. These commands produce local build artifacts.

```sh
arduino-cli compile --fqbn esp32:esp32:esp32:DebugLevel=error --libraries libraries \
  --build-property 'compiler.cpp.extra_flags=-DAUV_INTEGRATED_RUNTIME_COMMISSIONING=1 -DAUV_INTEGRATED_OPERATING_MODE=1 -DAUV_COMMS_CAMERA_WIRING_CONFIRMED=1 -DAUV_COMMS_ETH_SPI_MHZ=20 -DAUV_COMMS_CAMERA_SPI_HZ=5000000 -Werror=format' \
  AUV_Integrated

arduino-cli compile --fqbn esp32:esp32:esp32cam --libraries libraries \
  --build-property 'compiler.cpp.extra_flags=-DAUV_CAMERA_SPI_WIRING_CONFIRMED=1' \
  AUV_CameraSPI
```

The flags reproduce the documented controller and camera configuration. Verify the wiring and keep actuator power disconnected during initial bench checks on another vehicle. The firmware relies on the Arduino-ESP32 core for the camera, networking, RTOS, and board-support libraries.

## Run the console and host tests

From this directory, run `python3 dashboard/server.py --operating` and open `http://127.0.0.1:8080/` on the pilot computer. Use `--camera` to set the address if your dedicated tether subnet uses a different controller address.

Run `sh tests/run.sh` with C++17, Python 3 and Node.js available. The test runner uses local mocks for the controller and exercises the browser logic without connected hardware. The original host tests and firmware sources are preserved. The runner resolves Node.js from `PATH` or `NODE` so it works outside the build computer.

The [ESP32/W5500 recovery guide](https://matthewsakhno.com/esp32-w5500-rov-tether-recovery/#reproduce) shows how to compile the separate recovery policy and control-task tests, and explains how those checks relate to the controlled console-outage test.

## Verification

Both sketches compiled from this source with Arduino-ESP32 3.3.11 and the flags above. The integrated controller used 685,105 bytes of flash and 50,696 bytes of global RAM. The camera target used 372,553 bytes of flash and 34,244 bytes of global RAM. The host checks passed for framing, browser controls, sensor handling, network recovery, and the SPI camera protocol.

For measured tests, reproduced simulations and the system architecture, see the [engineering report](../docs/engineering-report.pdf).
