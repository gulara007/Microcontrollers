# Lab 9 (Lecture 10): Bluetooth Mesh, out of range through my own mesh

ESP-IDF v6.0.3, two ESP32-S3-DevKitC-1 boards, iPhone with nRF Mesh as the Provisioner (unicast 0x0001, default TTL 5).
Network: one NetKey, one AppKey, group 0xC000 "Field".

| Folder | Board | Started from | Used in | What I added |
|---|---|---|---|---|
| `lab09_board_A` | A (relay/proxy, on a power bank) | `onoff_models/onoff_server` | Levels 1–3 | −24 dBm transmit power; `CONFIG_BLE_MESH_SETTINGS=y` |
| `lab09_board_B` | B (on the laptop USB, COM14) | `onoff_models/onoff_server` | Levels 1–4 | `MSG` CSV log line, laptop keyboard task (`SENT`), −24 dBm, Sensor Client + `TEMP` log line; `CONFIG_BLE_MESH_SETTINGS=y`, `CONFIG_BLE_MESH_SENSOR_CLI=y` |
| `lab09_board_A_L4` | A (sensor) | `sensor_models/sensor_server` | Level 4 | property 0x0054 from the chip temperature sensor, published every 10 s (`PUB` log line), −24 dBm; `CONFIG_BLE_MESH_SETTINGS=y`; `PRIV_REQUIRES esp_driver_tsens …` |
| `Lab9_logs` | | | | monitor logs and `L4_temperature.csv` |

All changes in the C files are marked with `/* Lab 9 ... */` comments.

## Build and flash

Open the ESP-IDF terminal, then for each board:

```
cd lab09_board_B
idf.py set-target esp32s3
idf.py -p COM14 erase-flash flash monitor
```

`erase-flash` is needed the first time, or whenever the models change (the node keeps its network in flash because of `CONFIG_BLE_MESH_SETTINGS=y`). After that use `idf.py -p COMx build flash` to keep the network.

## Log formats

- Board B, every received Generic OnOff message: `MSG,time_ms,src,dst,ttl_left,rssi,opcode`
  (TTL 5 = from the phone directly, 4 = forwarded once by A; RSSI 0 = arrived over the GATT proxy connection)
- Board B, after typing 1 or 0 in `idf.py monitor`: `SENT,time_ms,value`
- Board A (Level 4), every 10 s: `PUB,time_ms,degC,access payload bytes,result`
- Board B (Level 4), every reading: `TEMP,time_ms,src,ttl_left,rssi,degC`

## nRF Mesh configuration

- Levels 1–3: on both boards add App Key 1, bind it to Generic OnOff Server (element 1), subscribe to Field 0xC000; on B also Set Publication → Field 0xC000.
- Level 3 test through A: phone proxy = Board_A, Board_B → Configuration Server → GATT Proxy Off.
- Level 4: A → Sensor Server: bind App Key 1, Set Publication → Field 0xC000; B → Sensor Client: bind App Key 1, subscribe to Field 0xC000.
