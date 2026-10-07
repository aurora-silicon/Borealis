# Native27 receive-frame port: failure cases before implementation

Reference: linux-x1n1/drivers/net/wireless/apple/centauri/centauri_wifi.c,
`data_rx_frame()` and its caller. The current Windows prototype rejects every
extended prefix and does not check the deliverable bit.

- Recycle completions without footer bit 7; never deliver them to Windows.
- Legacy packets: offset is footer padding; payload length subtracts padding.
- Native27 extended packets: offset is little-endian u16 at buffer+2;
  payload length still subtracts footer padding, not the extended offset.
  Offset+payload may exceed completion length while remaining inside the
  owned receive buffer; reject only when it exceeds the buffer capacity.
- Reject short Ethernet frames, completion length over capacity, truncated
  extended-prefix headers, offset out of range and payload crossing the end.
- A rejected frame must not alter output slice state or enqueue any packet.
- Exact-capacity packets and nonzero padding must not lose Ethernet bytes.
- No allocations, extra packet copies, ring stalls or changes to completion
  ownership in the decoder. Keep existing repost/backpressure behavior.

These tests cover the byte-slice contract only. They do not prove the missing
Control/DART provider, Windows WLAN integration, firmware boot, interrupts,
association, Bluetooth or physical packet delivery.
