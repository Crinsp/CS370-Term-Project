# 9. Profiles

Status: proposed, added after the M2 snapshot. Owner: Gerritt. Species presets are a later change. A simple day-range comparison (profile target vs. live DHT/light reading, no trend or history) is implemented in the dashboard (`dashboard/advisory.py`) -- not a separate C "analysis" component, no network calls, no prediction. The actual drift-model / trend-prediction analysis this doc originally meant is still not designed and still has no owner; the simple comparison does not resolve that, and nobody should treat the advisory card as "the analysis is done."

## Why

The sensors measure the inside of the tank (temperature, humidity, light). They cannot know which species lives there, what range is right for it, whether the room has air conditioning, or whether a window gets sun. A profile holds those facts, entered by the user in the web GUI, so the analysis can compare the readings with what this keeper actually wants. Nothing in a profile is measured, and the dashboard must say so wherever it uses one.

## Files

```
$CS370_DATA_DIR/profiles/<name>.profile    one profile
$CS370_DATA_DIR/profiles/active            the name of the profile in use, one line
```

The directory defaults to `~/.local/share/cs370/data/profiles`. Plain text, so a person can read and fix one by hand.

## Format (`format=1`)

`key=value` lines, at most 4096 bytes, LF line endings. The first real line is `format=1`. Blank lines and lines starting with `#` are ignored. A value is everything after the first `=`, with no trimming.

| Key | Required | Meaning | Rule |
|---|---|---|---|
| `name` | yes | profile name, equals the file name without `.profile` | 1-32 of `A-Z a-z 0-9 _ -` |
| `species_preset` | yes | `custom`, or a preset id (later change) | `custom` or 1-32 of `a-z 0-9 _ -` |
| `target_rh_min`, `target_rh_max` | yes | wanted %RH, daytime | 0 <= min < max <= 100 |
| `target_temp_min`, `target_temp_max` | yes | wanted degC, daytime | 0 <= min < max <= 50 |
| `night_rh_min`, `night_rh_max`, `night_temp_min`, `night_temp_max` | no, all four or none | night ranges | same bounds |
| `ac_setpoint_c`, `ac_range_c` | no, both or neither | room AC setpoint and its swing (plus or minus) | 10 to 35; 0 to 10 |
| `sunlight` | no | `none`, `indirect` or `direct` | absent means unknown, which is not `none` |
| `lamp_on_hour`, `lamp_off_hour` | no, both or neither | tank lamp schedule, local hour | whole hours 0 to 23, not equal |
| `location_label` | no | where the tank is; shown, never used in a calculation | UTF-8, at most 64 bytes |
| `notes` | no | free text, shown only | UTF-8, at most 200 bytes |

Numbers take at most one decimal place (`55.5`); they are held as fixed point times ten, like `struct cs370_record`. Free text may not contain control characters.

The validator is strict on purpose: an unknown key, a repeated key, a missing `=`, a CR character, a NUL byte, a malformed number or a partial optional group is an error, never silently ignored. A typo must not turn into "not set". Absent optional values mean "not provided", never zero.

There is no geographic lookup: the product makes no network calls, and a place name with no weather data behind it adds nothing to a calculation, so location is a label.

## Who decides what is valid

`src/profile/profile.c` (`profile_parse`, `profile_validate`, `profile_serialize`, `profile_load`, `profile_active_name`) is the one authority. The analysis will load profiles with it, so it never sees a value that was not checked. `build/profilecheck` wraps the same parser for other programs:

```
profilecheck [--expect-name NAME] FILE|-     exit 0 and "ok", or exit 1 and a reason on stderr
```

## How the GUI saves a profile

`tools/profile.py` is the Python side, for the dashboard to import. `save(profiles_dir, name, text)` checks the name (it becomes a file name, so `../x` is refused), runs `profilecheck --expect-name` on the text, and only then writes: temp file in the same directory, fsync, rename over the old file, fsync of the directory. A profile that fails the check is never written, and a failed write leaves the old file untouched. The error message (for example `line 8: sunlight must be none, indirect or direct`) is the validator's own and can be shown to the user as is. Python does not duplicate any validation rules except the name pattern. `list_profiles`, `read` (returns the fields as strings for the edit form, after validating), `get_active`, `set_active` and `delete` complete the set. Deleting the active profile also clears the pointer.

The form itself is the teammate's to build; the fields above are what it needs, and the validator's messages are its error text.

## Not decided here

- Species presets (a table of care ranges with sources) and how a preset pre-fills a profile: next change, from the source document the team supplies. A preset only fills in numbers; the profile file holds the numbers, so changing a preset later never alters an existing profile.
- What the real drift-model/trend analysis (the separate "AN" component in `docs/design/01-architecture.md`, distinct from `dashboard/advisory.py`'s simple comparison) does with a profile, and who owns it.
