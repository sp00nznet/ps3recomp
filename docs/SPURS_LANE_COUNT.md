# SPURS lane count

`SPURS_LANES=N` selects the worker count for each SPURS instance that requests more than one lane. `N` is a decimal number from 1 to 6. An unset, empty or invalid value keeps the requested count. An instance that requests one lane always keeps one lane.

The setting is off by default. Initialization reads it for each instance. The initialization log shows the requested count and the effective count. Guest state and `cellSpursGetInfo` report the effective count.

Each lane uses one host worker thread. More lanes can help when all existing lanes have work. More lanes can also increase host CPU use or reduce performance. A game can size its own state for the requested count. A change to that count can break the game. Compare behavior before you enable this setting for a port.

## Checks

`python tools/test_spurs_lane_count.py` checks the parser on Windows, Linux and macOS. It covers valid, missing, malformed, out-of-range and overflowing values.

`python tools/test_spurs_api_limits.py` checks the public initialization APIs on Linux and macOS. It checks the effective count in guest state and `cellSpursGetInfo`. It also checks one-lane preservation, thread IDs and invalid requests.
