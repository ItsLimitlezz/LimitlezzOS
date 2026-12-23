# Local App Samples

These packages can be copied into a T-Deck SD/appfs app root.

Lua programs (API 0.2), a good start for your own app:

- `pocket-calc`: a calculator with touch, keyboard and trackball
- `brick-out`: a small game with sprites, a saved best score and levels

The others are SDK 0.1 samples. They use only manifest metadata, bounded display
text, foreground actions, read-only tokens and scoped counter storage, and run no
code.

Install into a simulator or card-style root:

```sh
python scripts/validate_local_app_samples.py --install-root .pio/local-app-samples --clean
```

The resulting layout is:

```text
.pio/local-app-samples/apps/<sample>/manifest.json
.pio/local-app-samples/apps/<sample>/main.lua
```

For hardware, copy the package folders under one of the firmware scan roots:

- `/sd/limitlezz/apps/`
- `/sd/apps/`
- `/appfs/apps/`

