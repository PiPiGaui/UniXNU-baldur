# Y700 camera sensor tests

The tablet captures internal colour bars from one sensor at a time. Both paths use CSID Lite 1 and VFE Lite 1, then convert packed RAW10 to 640×480 YUY2. This test does not capture a live scene or register an AVFoundation camera.

| Sensor | Selection | Receiver | Active pixels | RAW10 row stride |
|---|---|---|---|---|
| GC08A8 front | default | CSIPHY2 | 3264×2448 | 4080 bytes |
| S5KJNS rear | --rear | CSIPHY3 | 4080×3072 | 5104 bytes |

The rear sensor can return either byte order for its ID immediately after reset. After configuration, verify 0x38ee, standby, dimensions, timing, four lanes and the internal pattern before streaming. Each rear row carries 5100 bytes of samples and four bytes of padding. A separate 16 KiB tail checks the end of each rear buffer.

Build from `package/BaldurCamera` on an arm64 Mac.

```sh
clang -arch arm64 -Wall -Wextra -Werror -O2 tools/baldur-cam.c \
  -framework CoreFoundation -framework CoreMedia -framework CoreVideo -o baldur-cam
codesign -s - -f baldur-cam
```

Run `sudo /Library/UniXNU/baldur-cam --frames 320` on the tablet to capture 320 consecutive test frames in one sensor session. Use `sudo /Library/UniXNU/baldur-cam --rear --frames 320` to test the rear sensor. The range is 2 through 900. Omitting `--frames` selects 32 on either sensor.

The client creates independent Core Video pixel buffers and Core Media samples. It checks every active row using the returned stride and prints the bar centres and timestamps to stderr. Nothing is saved by default. The optional `--stdout` switch sends tightly packed YUY2 to a pipe or file. Always check the exit code before using any output.

The ABI in `BaldurCamFrame.h` uses two concurrent calls to `hw.baldur_cam_yuy2`. A writer submits a nonzero session number and index zero, with no output pointer, and waits for completion including sensor shutdown. A reader uses the same session number and requests indices 1 through the selected count in order. The 16-byte writer request `BaldurCamSensorStart` selects S5KJNS by chip ID and specifies the count. The original front writer formats still work. A `BaldurCamStart` specifies the count. The shorter `BaldurCamRequest` still starts a 32-frame session and remains the format for every read. The timestamp is the host observation of CSID completion in Mach absolute ticks, before conversion. For N frames the client measures N−1 intervals, excluding setup and teardown.

The reader copies a converted frame while holding the queue lock and releases the lock before copying to userspace. Neither call retains a DMA buffer on behalf of the application. If all four slots contain unread frames, capture stops before the next slot can be overwritten. The normal shutdown path drains hardware and detaches DMA mappings. The writer reports `EOVERFLOW` on a clean overrun. A reader that returns after teardown may see `ENOENT`. After a successful capture the writer waits up to 500 ms for the final read. Both calls must succeed.

SPDX-License-Identifier: BSD-2-Clause-Patent
