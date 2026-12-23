from onl.platform.base import *
from onl.platform.accton import *
from time import sleep
import os
import re

init_ipmi_dev = [
    'echo "remove,kcs,i/o,0xca2" > /sys/module/ipmi_si/parameters/hotmod',
    'echo "add,kcs,i/o,0xca2" > /sys/module/ipmi_si/parameters/hotmod']

ATTEMPTS = 5
INTERVAL = 3

def init_ipmi_dev_intf():
    attempts = ATTEMPTS
    interval = INTERVAL

    while attempts:
        if os.path.exists('/dev/ipmi0') or os.path.exists('/dev/ipmidev/0'):
            return (True, (ATTEMPTS - attempts) * interval)

        for cmd in init_ipmi_dev:
            subprocess.Popen(cmd, shell=True, stdout=subprocess.PIPE,
                             stderr=subprocess.PIPE).communicate()

        attempts -= 1
        sleep(interval)

    return (False, ATTEMPTS * interval)

def init_ipmi_oem_cmd():
    attempts = ATTEMPTS
    interval = INTERVAL

    while attempts:
        process = subprocess.Popen("ipmitool raw 0x34 0x95", shell=True,
                                   stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        process.communicate()
        if process.returncode == 0:
            return (True, (ATTEMPTS - attempts) * interval)

        attempts -= 1
        sleep(interval)

    return (False, ATTEMPTS * interval)

OCORES_ADAPTER_NAME = 'i2c-ocores'
OCORES_ADAPTER_COUNT = 66
OCORES_WAIT_ATTEMPTS = 10
OCORES_WAIT_INTERVAL = 1
OCORES_PARENT_RE = re.compile(r'^ocores-i2c\.(\d+)$')

def find_ocores_buses():
    """Return ({port_index: [bus, ...]}, [ignored adapter descriptions]).

    The fpga driver creates the platform device "ocores-i2c.<id>" with
    id = port_index | (mask << 8), so the port index is id & 0xFF. The i2c
    adapter is /sys/devices/platform/ocores-i2c.<id>/i2c-<bus>.
    """
    found = {}
    ignored = []
    base = '/sys/bus/i2c/devices'
    try:
        entries = os.listdir(base)
    except OSError:
        return (found, ignored)

    for entry in sorted(entries):
        if not entry.startswith('i2c-'):
            continue
        try:
            bus = int(entry[4:])
            with open('%s/%s/name' % (base, entry)) as f:
                name = f.read().strip()
            if name != OCORES_ADAPTER_NAME:
                continue
            parent = os.path.basename(
                os.path.dirname(os.path.realpath('%s/%s' % (base, entry))))
        except (ValueError, IOError, OSError):
            continue

        m = OCORES_PARENT_RE.match(parent)
        if m is None:
            ignored.append('%s (parent %s)' % (entry, parent))
            continue
        index = int(m.group(1)) & 0xFF
        found.setdefault(index, []).append(bus)

    return (found, ignored)

def wait_ocores_buses():
    """Wait until port indices 0..OCORES_ADAPTER_COUNT-1 are all present."""
    attempts = OCORES_WAIT_ATTEMPTS
    while True:
        (found, ignored) = find_ocores_buses()
        missing = [i for i in range(OCORES_ADAPTER_COUNT) if i not in found]
        if not missing or not attempts:
            return (found, ignored)
        attempts -= 1
        sleep(OCORES_WAIT_INTERVAL)

def init_ipmi():
    attempts = ATTEMPTS
    interval = 60

    while attempts:
        attempts -= 1

        (status, elapsed_dev) = init_ipmi_dev_intf()
        if not status:
            sleep(interval - elapsed_dev)
            continue

        (status, elapsed_oem) = init_ipmi_oem_cmd()
        if not status:
            sleep(interval - elapsed_dev - elapsed_oem)
            continue

        print('IPMI dev interface is ready.')
        return True

    print('Failed to initialize IPMI dev interface')
    return False

class OnlPlatform_x86_64_accton_as1813_64o_r0(OnlPlatformAccton,
                                              OnlPlatformPortConfig_64x800_2x25):

    PLATFORM='x86-64-accton-as1813-64o-r0'
    MODEL="AS1813-64O"
    SYS_OBJECT_ID=".1813.64"

    def modprobe(self, module):
        subprocess.check_call("modprobe %s" % module, shell=True)

    def baseconfig(self):
        if init_ipmi() is not True:
            return False

        self.modprobe('optoe')

        # CPU temperature sensor (AMD). Not fatal if it is unavailable.
        try:
            self.modprobe('k10temp')
        except Exception as e:
            print('Failed to load k10temp: %s' % e)

        # Shared IPMI helper used by the fan/psu/thermal/sys/leds drivers
        self.insmod('accton_ipmi_intf')

        # Load platform drivers
        for m in ['fpga', 'i2c-ocores', 'fan', 'psu', 'thermal', 'sys', 'leds']:
            self.insmod("x86-64-accton-as1813-64o-%s" % m)

        # Wait for FPGA driver to create i2c adapters
        sleep(2)

        # i2c bus layout: the bus numbers of the ocores adapters are not
        # fixed (they depend on which other i2c adapters exist). The FPGA
        # driver creates one platform device "ocores-i2c.<id>" per port with
        # id = port_index | (mask << 8), where port_index is 0-based, so port
        # N (1~66) uses the adapter whose platform device has index N-1.
        (found, ignored) = wait_ocores_buses()
        for item in ignored:
            print('Ignoring i2c-ocores adapter with unexpected parent: %s' % item)
        missing = [i for i in range(OCORES_ADAPTER_COUNT) if i not in found]
        duplicate = sorted([i for i in found if len(found[i]) > 1])
        extra = sorted([i for i in found if i >= OCORES_ADAPTER_COUNT])
        if missing or duplicate or extra:
            print('Error: i2c-ocores adapters do not match the expected %d ports: '
                  'missing port indices %s, duplicate port indices %s, '
                  'unexpected port indices %s' %
                  (OCORES_ADAPTER_COUNT, missing, duplicate, extra))
            return False
        ocores_buses = dict((i, found[i][0]) for i in found)

        # Enable clock source
        subprocess.call('ipmitool raw 0x34 0x23 0x65 0x12 0x3f', shell=True)

        # Enable EFUSE for all OSFP ports
        for reg in range(0x70, 0x78):
            subprocess.call('ipmitool raw 0x34 0x23 0x61 0x%02x 0xff' % reg,
                            shell=True)

        # Release reset for all OSFP ports
        for port in range(1, 65):
            subprocess.call('echo 0 > /sys/devices/platform/as1813_64o_fpga/module_reset_%d' % port,
                            shell=True)

        # Instantiate optoe devices on each port
        for port in range(1, 67):
            bus = ocores_buses[port - 1]
            devtype = 'optoe3' if port <= 64 else 'optoe2'
            self.new_i2c_device(devtype, 0x50, bus)
            subprocess.call('echo port%d > /sys/bus/i2c/devices/%d-0050/port_name' % (port, bus),
                            shell=True)

        # Read back port_name to verify what ONLP will find
        bad_ports = []
        for port in range(1, 67):
            bus = ocores_buses[port - 1]
            try:
                with open('/sys/bus/i2c/devices/%d-0050/port_name' % bus) as f:
                    if f.read().strip() != 'port%d' % port:
                        bad_ports.append(port)
            except (IOError, OSError):
                bad_ports.append(port)
        if bad_ports:
            print('Error: port_name verification failed for ports %s' % bad_ports)

        return True
