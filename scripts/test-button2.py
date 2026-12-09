sudo python3 - <<'PY'
import usb.core
import usb.util
import time

dev = usb.core.find(idVendor=0x1d34, idProduct=0x000d)
if dev is None:
    raise SystemExit("Device not found")

if dev.is_kernel_driver_active(0):
    print("Detaching kernel driver")
    dev.detach_kernel_driver(0)

dev.set_configuration()
cfg = dev.get_active_configuration()
intf = cfg[(0, 0)]

ep = None
for e in intf:
    if usb.util.endpoint_direction(e.bEndpointAddress) == usb.util.ENDPOINT_IN:
        ep = e
        break

if ep is None:
    raise SystemExit("No IN endpoint found")

print(f"Reading endpoint 0x{ep.bEndpointAddress:02x} ...")
while True:
    try:
        data = dev.read(ep.bEndpointAddress, ep.wMaxPacketSize, timeout=200)
        print(bytes(data).hex(' '))
    except usb.core.USBTimeoutError:
        pass
    time.sleep(0.01)
PY
