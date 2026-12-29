# Known issues

## Scope

- Nikon ZR firmware C2.00 only.
- Tested only on macOS with Apple silicon. Card images are made with macOS tools, so the GUI does not start on Linux or Windows.
- Nothing has been compared with a real camera, apart from the structure of the recorded files.

## Speed

- The emulator is slower than the camera. On an otherwise idle Mac with an Apple M3 Max, 15 seconds of recording give about:

  | Format | Video |
  | --- | --- |
  | R3D 6K 59.94p | 12.5 s |
  | N-RAW 6K 59.94p | 13 s |
  | H.265 UHD 29.97p | 10 s |
  | H.265 5.4K 25p | 6.7 s |

  On a busy Mac it is less. With all cores loaded, H.265 gave 3 to 4 seconds. The clips are complete, only shorter.
- PHOTO live view runs at about 80 to 90 % of the camera's speed. VIDEO live view reaches 100 %.
- Opening the menu can take several seconds, longer when the Mac is busy or more cameras run.
- Saving camera settings switches the camera off and on again, because the firmware writes them only at power-off. The camera is ready again after 9 to 20 seconds, on a busy Mac after 15 to 45 seconds.

## Picture and sound

- Image processing, RAW compression, HEVC, AVC and JPEG are working replacements for Nikon's hardware and microcode. Colour, noise, sharpness, exposure and file sizes do not match the camera.
- R3D colour near black and white is not calibrated.
- 10-bit H.265 holds a picture of 8-bit precision.
- Proxy audio uses a simulated AAC codec. Audio levels and timing have not been calibrated against a physical camera.
- Autofocus works against a synthetic lens. It shows how the firmware behaves, not how well it focuses. The lens reports no focus error over the picture, because the simulated picture has none.
- Faces are not recognised in the picture. The simulated detector gets the position of the faces from the test scene (`faces`) or from the setting for faces; animals and vehicles are never found. Everything after that is the firmware's work: choosing a face, tracking it and drawing the frames around faces and eyes.
- In PHOTO the first press of the shutter button after a start takes no picture when it is held for less than about 1.1 seconds. The camera restarts live view first, and stopping it takes one second in the emulator. A press is lost as well while live view is coming back after a picture, for about 2 seconds after the press before it; `input_ready` in `/api/status` is false until then.

## Recording

- `ZRUI_WAVE5_SYNC=0` is for diagnosis only. The encoder's time on the Mac then counts as camera time, and H.265 recording can be interrupted or crash the firmware on a busy Mac.
- ProRes is not recorded.
- REC is ignored for about 2 seconds after live view starts and after a recording. This is the firmware's own behaviour.
- After stopping, wait about 20 seconds before you power off. Otherwise the clip is missing on the card.

## Camera control

- PHOTO to VIDEO goes through the menu. Switching directly from live view freezes the picture.
- The camera cannot wake from standby, so standby is turned off. Photo mode with standby on can crash.
- Starting with a RAW format saved in the settings can leave live view black. The app then switches to H.265 and back.
- If the firmware crashes, the window shows "FW fault". Restart, or use Restart without AF.
- Changing settings in the first 30 seconds after start can prevent recording. The setups wait for this.
- Menu setups follow the English menu. Other languages are not supported by them.
- HDMI, USB and external power are only simulated states of the emulator. The camera does not react to them, and nothing connects to a real device.
- The temperatures are input. They say nothing about how fast or how much a real camera heats up, and recording does not warm the simulated one. A hot battery is not simulated.
- Wi-Fi is limited to simulated answers for the firmware. There is no radio and no network traffic.
- Bluetooth is not emulated.
- The timecode signal reaches the microphone input, but the camera does not read the timecode from it.
