# Thermostat Recorder

Read-only diagnostic utility for Mitsubishi IT Protocol ESPHome nodes. It connects directly over the encrypted native ESPHome API—no Home Assistant or USB connection is needed.

## Requirements and Safety

- Python 3.11+
- Target firmware compiled and enabled with `VERBOSE` logging; logger tag levels must not filter `mitsubishi_itp.*` or `mitp.*` down:

  ```yaml
  logger:
    level: VERBOSE
  ```

`VERBOSE` logging increases device load and logs sensitive data. Keep the config file mode `0600`, keep `.venv`, config, and output outside the repository, never commit keys or captures, and do not post raw captures.

## Setup and Usage

Run from `tools/thermostat_recorder/` with `.venv` outside the repository:

```sh
python3 -m venv "$HOME/.venvs/thermostat-recorder"
source "$HOME/.venvs/thermostat-recorder/bin/activate"
pip install -r requirements.txt
python recorder.py "$HOME/.config/thermostat-recorder/nodes.yaml" --output "$HOME/thermostat-captures"
```

Press `Ctrl-C` to flush buffered data and exit cleanly. Run tests with:

```sh
python -m unittest test_recorder
```

## Configuration

The YAML config is a top-level list of mappings:

```yaml
- name: living-room
  key: "<base64-encoded-32-byte-key>"
- name: bedroom
  host: 192.0.2.20
  port: 6053
  key: "<base64-encoded-32-byte-key>"
  trace_retries: false
  trace_sets: false
```

- `name` (required): ESPHome node name.
- `key` (required): `api.encryption.key` (base64-encoded 32 bytes; `!secret` is not supported).
- `host` (optional): Defaults to `<name>.local`; IP addresses are supported.
- `port` (optional): Defaults to `6053`.
- `trace_retries` (optional boolean, default `false`): Save retry traces.
- `trace_sets` (optional boolean, default `false`): Save set traces (requires timing patch).

## Outputs

A single daily `stats-YYYY-MM-DD.jsonl` file combines device rows keyed by `node`, written every 5 minutes (UTC). Inspect `start`/`end`, `connected_s`, and `disconnects` for disconnects and partial intervals.

Estimate retry rate across continuous windows by summing counts before dividing—`sum(gets.repeated_groups) / (sum(gets.requests) - sum(gets.repeats))`—and guarding against a zero denominator. Retries are counted as identical consecutive GETs within `<1s` by receipt time, ignoring non-GETs; batching may mimic retries. Adapter polls and `cache_hits` are tracked separately. Stock `itp-packet` v2 counts visible log lines only—no hidden cache hits and no timings.

For exact aggregate retry rates, measure across a complete recording session: each repeat group is counted with its second `GET`, which may fall in the next 5-minute bucket after the first and cause partial ranges to exceed 100%.

All timestamps and windows use host reception time except `timing.*` metrics. There is no guarantee against gaps in logs or captures, and saved traces may include unrelated device logs.

- **Auto fan transitions**: Detected from the head selected setting or API climate state; saves a `.log` covering 10 min before and 5 min after. Independent confirmations can describe the same change.
- **`retries/`** (opt-in): Saves 30s before and 10s after retries.
- **`sets/`** (opt-in, requires patch): Saves 10s before and 15s after `mitp.set`.

`retries/` and `sets/` captures can grow continuously.

## Optional Timing Patch

Apply [thermostat-timing.patch](https://gist.github.com/mrzv/473c869983f6ae60b114628f90c37d02) to `muart-group/itp-packet` at `f7cc1682`:

```sh
git apply thermostat-timing.patch
```

Apply it inside that library before building and ensure ESPHome uses the patched copy. It adds `timing.wall_cache_hits` (by command) and `timing.response_ms` (from ESP parse to UART submission, excluding early SET ACK and skipped replies).
