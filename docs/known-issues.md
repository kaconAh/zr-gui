# Known issues

## Scope

- Nikon ZR firmware C2.00 only.
- Tested only on macOS with Apple silicon. Card images are made with macOS tools, so the GUI does not start on Linux or Windows.
- Nothing has been compared with a real camera, apart from the structure of the recorded files.

## Speed

- The emulator is slower than the camera. Recording for 15 seconds gives about 4 seconds of 25p video.
- Opening the menu can take several seconds, longer when the Mac is busy or more cameras run.
- Saving camera settings takes 3 to 5 minutes, because the firmware writes them only on its way to standby.

## Picture and sound

- Image processing, RAW compression, HEVC, AVC and JPEG are working replacements for Nikon's hardware and microcode. Colour, noise, sharpness, exposure and file sizes do not match the camera.
- R3D colour near black and white is not calibrated.
- 10-bit H.265 holds a picture of 8-bit precision.
- Proxy audio uses a simulated AAC codec. Audio levels and timing have not been calibrated against a physical camera.
- Autofocus works against a synthetic lens. It shows how the firmware behaves, not how well it focuses. Subject tracking always answers "nothing found".

## Recording

- H.265 on a busy Mac can be interrupted or crash the firmware, most often at 5.4K.
- H.265 MOV clips can hold fewer frames than their length suggests.
- With `ZRUI_WAVE5_SYNC=1`, H.265 recording ends by itself.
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
- Wi-Fi, Bluetooth, USB and HDMI are not emulated.
