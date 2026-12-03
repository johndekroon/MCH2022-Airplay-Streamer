# Publishing in the Hatchery

The [Hatchery](https://mch2022.badge.team) is the badge's app store. The launcher lists
its apps under **Hatchery**, installs one into AppFS and keeps it up to date with
**Update apps**. This page is how a release of this app gets there.

## What the Hatchery needs

| File | What it is |
| --- | --- |
| `main.bin` | The app: the `mch2022-bt` build's `firmware.bin`. The launcher installs only a file of exactly this name into AppFS. |
| `icon.png` | 32×32 icon in the launcher's app list (`hatchery/icon.png`, drawn by `scripts/gen_hatchery_icon.py`) |
| `README.md` | The description, shown on the website and on the badge (`hatchery/README.md`) |

`scripts/hatchery_bundle.py` puts the three in one folder. It refuses a binary that is
not this app, that is larger than an app may be, or that was built from uncommitted
changes (its version ends in `-dirty`):

```bash
pio run -e mch2022-bt
python3 scripts/hatchery_bundle.py .pio/build/mch2022-bt/firmware.bin out/hatchery
```

CI does the same for every push to `main`: the `hatchery` artifact of the build job holds
the folder.

## Publishing

Uploads go through the website; there is no upload API.

1. Log in at https://mch2022.badge.team (register first if needed).
2. **First time only**: add a project with
   - name **AirPlay**, which makes the slug `airplay`. The slug is the app's name in
     AppFS, so it replaces an `airplay` pushed with `app_push.py`.
   - type **ESP32 native binaries**, badge **mch2022**, category **utility**
   - license **GPL-3.0-or-later**, and the text of `hatchery/README.md` as the
     description. Leave the description empty and the badge's app info screen may crash.
3. Remove the `__init__.py` the Hatchery adds to a new project, and upload `main.bin` and
   `icon.png`.
4. Tick **Publish**. Each publish gets the next revision number, which is the version the
   launcher compares for **Update apps**.

## Testing a release

- Install it on a badge from the launcher's **Hatchery** menu, once, before telling
  anyone. The launcher downloads the whole `main.bin` into RAM before it writes it to
  AppFS; at about 2.3 MB this app is larger than any other Hatchery app so far.
- The launcher needs as much free space in AppFS as the app's size, even when it replaces
  an older copy.
- An app installed from the Hatchery carries the Hatchery revision as its AppFS version.
  Pushing a test build over it with `app_push.py` and another version number makes the
  launcher warn on each start until it is installed from the Hatchery again.

The app's own version, shown on the About page and the web UI, comes from `version.txt`
and the commit it was built from; it is independent of the Hatchery revision.
