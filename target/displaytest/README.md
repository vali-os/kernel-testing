# displaytest

Board test service for the native Raspberry Pi 4 and 5 display driver (`bcm-display`).
It is never part of normal OS images. Build an image containing it with:

```sh
python3 testing/sdtransfer_image.py --program displaytest \
    --build build/rpi4 --output build/rpi4-displaytest.img
```

On boot, `displaytest` finds the `display` protocol through `deviced`, opens a control session, creates two 1920x1080 `XRGB8888` images, paints image 0 solid red and image 1 with 8-bar SMPTE color bars, applies image 0, flips to image 1, waits for `presented` and `released` events, and keeps the color bars visible on HDMI0.

Expected serial log line on success:

```text
displaytest: PASS color bars active on HDMI0
```
