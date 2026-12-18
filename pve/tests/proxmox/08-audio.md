# 08 — Audio from the VM to the browser

**Changes anything:** no. Needs test 07.

## Why

The agent receives the guest's audio from QEMU, converts it to 48 kHz stereo and sends it as
Opus in the WebRTC stream. It only encodes while a viewer is watching that VM.

## Steps

1. Play a steady 440 Hz tone in the guest for 20 seconds. If the VM has the QEMU guest agent
   (`agent: 1` and the service running in Windows), do it from the node:

   ```bash
   qm guest exec DBUS_VM --synchronous 0 -- powershell -NoProfile -Command "1..20 | ForEach-Object { [console]::beep(440,1000) }"
   ```

   Commands run this way start in Windows' service session; if the probe hears nothing, use
   the human way below before concluding audio is broken.

   Otherwise **[HUMAN]**: ask the user to play a steady tone or music in the guest (e.g. a
   "440 Hz test tone" video).

2. While it plays (on the workstation):

   ```bash
   node viewer_probe.mjs "http://NODE_IP:PORT/?token=$TOKEN" --display vm-DBUS_VM --seconds 6 --audio
   ```

3. **[HUMAN]** In a desktop browser with the viewer on `DBUS_VM` (click into the page once;
   browsers only play sound after a user gesture). Ask:
   - "Do you hear the sound? Is it clean, without crackles or dropouts?"
   - "Roughly how far behind the picture is the sound? Try clicking something that makes a
     sound in Windows."
   - "Switch the viewer to another VM and back. Does the sound stop and come back?"

4. Check the log for audio errors (on the node):

   ```bash
   journalctl -u tailremote-pve --since '-10min' --no-pager | grep -i -E 'audio|opus' | tail -10
   ```

## Expected

- Probe: `audio.rms` clearly above 0.01 while sound plays; with the 440 Hz tone,
  `audio.dominantHz` within about 15 Hz of 440.
- Clean sound, delay well under half a second, and it follows the VM switch.

## Record

Probe JSON, the user's answers, and any audio log lines.

## If it fails

- If the log shows no `audio` in the `connected via QEMU D-Bus display` line, test 07 didn't
  take effect: check `qm showcmd` again.
- `no audio track in the stream`: record the browser and version.
- Windows plays sound but nothing arrives: ask the user to check Windows' default playback
  device is the HDA device.
