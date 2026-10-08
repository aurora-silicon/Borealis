# Shared Windows Wi-Fi frontend components

`WifiBss` validates a completed beacon or probe response and exposes a borrowed
view of its body and information elements. N1 uses it for its existing manual
scan cache and an optional synchronous scan sink. The sink must consume the view
before returning; the receive buffer is subsequently recycled. The parser only
derives channels from the 2.4/5 GHz DS/HT formats and does not establish 6 GHz
support.

These are frontend building blocks. N1's WiFiCx device registration, task
dispatch, association and host-key installation are not wired up by this change.
The existing N1 manual adapter remains the active frontend. The M2 driver is
unchanged.

Run `bash tests/run-host.sh` for the portable parser's ASan/UBSan checks, including
truncated frames/IEs, RSN list bounds, duplicate/conflicting elements, hidden and
binary SSIDs, and arbitrary inputs. Hardware scan/reconnect coverage is recorded
with the N1 driver; these host checks alone do not qualify radio behavior or
native WLAN connectivity.
