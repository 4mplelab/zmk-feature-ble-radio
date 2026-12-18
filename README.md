# zmk-feature-ble-radio

A ZMK module that lets a Studio app (such as 4mple Keeb Studio) change the keyboard's BLE name and
transmit power, and show how strong each BLE link is.

## What it adds

Custom settings in the `simplelab__ble_radio` namespace ([zmk-feature-custom-settings](https://github.com/cormoran/zmk-feature-custom-settings)).
Reading needs nothing; writing needs ZMK Studio unlocked.

| Key | Type | Where | What |
|---|---|---|---|
| `name` | string | central | The name hosts see when pairing. Empty: the build's `CONFIG_BT_DEVICE_NAME`. At most `CONFIG_BT_DEVICE_NAME_MAX` bytes (UTF-8). |
| `tx_power_dbm` | int32 | each half | Transmit power, from `CONFIG_ZMK_BLE_RADIO_TX_POWER_MIN` up to the build's `CONFIG_BT_CTLR_TX_PWR_DBM` (also the default). |

On the central, the `simplelab__ble_radio` Studio subsystem answers how strong each link is. Send
the byte `1`; the answer is `1` (version), the number of links, then 4 bytes per link:

| Byte | What |
|---|---|
| kind | `0` a host, `1` the split peripheral (another half) |
| rssi | int8 dBm as heard by the central, `127` when it could not be read |
| tx | int8 dBm the central transmits with |
| profile | the host's BLE profile index, `255` otherwise |

A host that was paired before keeps showing the old name until it is removed and paired again.

## Use

`config/west.yml`:

```yaml
    - name: zmk-feature-ble-radio
      remote: 4mplelab
      revision: main
```

Both halves' `.conf`:

```
CONFIG_ZMK_BLE_RADIO=y
```

It needs Zephyr's own BLE controller (`BT_LL_SW_SPLIT`, the default on nRF52) and turns on
`BT_CTLR_TX_PWR_DYNAMIC_CONTROL` and `BT_CTLR_CONN_RSSI`. The transmit power can only be lowered
from the level the firmware is built with, so a client cannot go past what the keyboard is certified for.

## License

MIT
