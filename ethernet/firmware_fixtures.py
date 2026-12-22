"""Device tree of Ethernet MACs for firmware_test.c, one MAC per case.

Each MAC sits below /macs at the unit address its case in firmware_test.c
names. A good MAC is shaped like the RP1 GEM of the Raspberry Pi 5 (the PHY
is a direct child) or like the GENET of the Raspberry Pi 4 (the PHY sits
below an MDIO child). Every other MAC differs from a good one in one property
or node, so the reader refuses it for that one reason.

Usage: firmware_fixtures.py <output directory>. Writes ethernet.dtb there.
"""
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent / 'firmware'))
from platform_fixtures import Tree, cells, string  # noqa: E402

# The GPIO controller that the reset lines name, and a PHY outside every MAC.
GPIO_PHANDLE = 1
OUTSIDE_PHANDLE = 2


class Phy:
    """A PHY node. Reg is an MDIO address or the raw bytes of "reg". Props
    replace or add to the good properties, None drops one."""

    def __init__(self, name='ethernet-phy@1', reg=1, **props):
        self.name = name
        self.reg = reg
        self.props = props


def _props(base, changes):
    merged = dict(base)
    for name, value in changes.items():
        if value is None:
            merged.pop(name, None)
        else:
            merged[name] = value
    return merged


def _emit(t, name, props, children=()):
    t.begin(name)
    for key, value in props.items():
        t.prop(key, value)
    for child in children:
        child(t)
    t.end()


def _phy_node(phy, phandle):
    reg = phy.reg if isinstance(phy.reg, bytes) else cells(phy.reg)
    base = {'reg': reg, 'phandle': cells(phandle)}
    props = {k.replace('_', '-'): v for k, v in phy.props.items()}
    return lambda t: _emit(t, phy.name, _props(base, props))


def direct(t, unit, phandle, mac=None, phy=None, extra=()):
    """A MAC whose PHY is its direct child, like the RP1 GEM."""
    mac = mac or {}
    phy = phy or Phy()
    base = {
        'compatible': string('test,mac-direct'),
        'reg': cells(unit, 0x100),
        '#address-cells': cells(1),
        '#size-cells': cells(0),
        'phy-mode': string('rgmii-id'),
        'phy-handle': cells(phandle),
    }
    _emit(t, f'ethernet@{unit:x}', _props(base, mac), [_phy_node(phy, phandle), *extra])


def separate(t, unit, phandle, mac=None, mdio=None, phy=None, wrap=False):
    """A MAC whose PHY sits below an MDIO child, like GENET. With wrap, one
    more node sits between the MAC and the MDIO node."""
    mac = mac or {}
    mdio = mdio or {}
    phy = phy or Phy()
    mdio_base = {
        'compatible': string('test,mdio'),
        'reg': cells(0xe14, 0x8),
        '#address-cells': cells(1),
        '#size-cells': cells(0),
    }
    mdio_node = lambda t: _emit(t, 'mdio@e14', _props(mdio_base, mdio), [_phy_node(phy, phandle)])
    if wrap:
        inner = mdio_node
        mdio_node = lambda t: _emit(t, 'bus@0', {'#address-cells': cells(1), '#size-cells': cells(1),
                                                 'reg': cells(0, 0x100)}, [inner])
    base = {
        'compatible': string('test,mac-mdio'),
        'reg': cells(unit, 0x1000),
        '#address-cells': cells(1),
        '#size-cells': cells(1),
        'phy-mode': string('rgmii-rxid'),
        'phy-handle': cells(phandle),
    }
    _emit(t, f'ethernet@{unit:x}', _props(base, mac), [mdio_node])


def line(pin, flags=0):
    return cells(GPIO_PHANDLE, pin, flags)


def build():
    t = Tree()
    t.begin('')
    t.prop('#address-cells', cells(1))
    t.prop('#size-cells', cells(1))
    t.begin('gpio@100')
    t.prop('reg', cells(0x100, 0x100))
    t.prop('gpio-controller', b'')
    t.prop('#gpio-cells', cells(2))
    t.prop('phandle', cells(GPIO_PHANDLE))
    t.end()
    t.begin('outside-phy@200')
    t.prop('reg', cells(0x200, 0x10))
    t.prop('phandle', cells(OUTSIDE_PHANDLE))
    t.end()
    t.begin('macs')
    t.prop('#address-cells', cells(1))
    t.prop('#size-cells', cells(1))

    # Good shapes.
    direct(t, 0x1000, 10,
           mac={'phy-connection-type': string('rgmii-id'), 'max-speed': cells(1000),
                'mac-address': bytes(6), 'local-mac-address': bytes([1, 0, 0, 0, 0, 4]),
                'address': bytes([2, 0, 0, 0, 0, 5])},
           phy=Phy('ethernet-phy@3', 3, max_speed=cells(100), reset_gpios=line(7, 1),
                   reset_assert_us=cells(10), reset_deassert_us=cells(20)),
           extra=[lambda t: _emit(t, 'ethernet-phy@4', {'reg': cells(4), 'status': string('disabled')})])
    separate(t, 0x2000, 11,
             mac={'phy-reset-gpios': line(9), 'phy-reset-duration': cells(3),
                  'phy-reset-post-delay': cells(4)})
    direct(t, 0x3000, 12, mac={'phy-mode': string('mii'), 'phy-reset-gpios': line(2, 1),
                               'local-mac-address': bytes(6)})
    direct(t, 0x3100, 13, mac={'phy-mode': None, 'phy-connection-type': string('rgmii-txid'),
                               'mac-address': bytes([6, 0, 0, 0, 0, 1]),
                               'address': bytes([4, 0, 0, 0, 0, 1])})

    # Refused links and PHYs.
    direct(t, 0x4000, 20, mac={'fixed-link': cells(0, 1, 1000, 0, 0)})
    direct(t, 0x4100, 21, mac={'managed': string('in-band-status')})
    direct(t, 0x4200, 22, extra=[lambda t: _emit(t, 'fixed-link', {'speed': cells(1000)})])
    direct(t, 0x4300, 23, mac={'phy-handle': None})
    direct(t, 0x4400, 24, mac={'phy-handle': cells(24, 0)})
    direct(t, 0x4500, 25, mac={'phy-handle': cells(OUTSIDE_PHANDLE)})
    direct(t, 0x4600, 26, mac={'phy-handle': cells(126), 'phandle': cells(126)})
    direct(t, 0x4700, 27, phy=Phy(status=string('disabled')))
    direct(t, 0x4800, 28, mac={'#size-cells': cells(1)})
    direct(t, 0x4900, 29, phy=Phy(reg=cells(1, 0)))
    direct(t, 0x4a00, 30, phy=Phy(reg=cells(32)))
    direct(t, 0x4b00, 31, phy=Phy(compatible=string('ethernet-phy-ieee802.3-c45')))
    direct(t, 0x4b10, 36, phy=Phy(clocks=cells(GPIO_PHANDLE, 1)))
    direct(t, 0x4b20, 37, phy=Phy(resets=cells(GPIO_PHANDLE, 2)))
    direct(t, 0x4b30, 38, phy=Phy(power_domains=cells(GPIO_PHANDLE, 3)))
    direct(t, 0x4b40, 39, phy=Phy(vddio_supply=cells(GPIO_PHANDLE)))
    separate(t, 0x4b50, 59, mdio={'clocks': cells(GPIO_PHANDLE, 4)})
    separate(t, 0x4c00, 32, wrap=True)
    separate(t, 0x4d00, 33, mdio={'compatible': string('test,other-mdio')})
    separate(t, 0x4e00, 34, mdio={'reg': cells(0xffc, 0x8)})
    separate(t, 0x4f00, 35, mdio={'reg': cells(0x10, 0)})

    # Refused wiring, addresses and speeds.
    direct(t, 0x5000, 40, mac={'phy-mode': None})
    direct(t, 0x5100, 41, mac={'phy-connection-type': string('rgmii')})
    direct(t, 0x5200, 42, mac={'phy-mode': b'rgmii-id'})
    direct(t, 0x5300, 43, mac={'phy-mode': string('sgmii')})
    direct(t, 0x5400, 44, mac={'phy-mode': b'rgmii-id\0x\0'})
    direct(t, 0x5500, 45, mac={'mac-address': bytes([2, 0, 0, 0, 0, 1, 0])})
    direct(t, 0x5600, 46, mac={'max-speed': cells(2500)})
    direct(t, 0x5700, 47, phy=Phy(max_speed=cells(100, 0)))

    # Refused reset lines and times.
    direct(t, 0x6000, 50, mac={'phy-reset-gpios': line(3)}, phy=Phy(reset_gpios=line(3)))
    direct(t, 0x6100, 51, phy=Phy(reset_gpios=line(3) + line(4)))
    direct(t, 0x6200, 52, phy=Phy(reset_gpios=line(3, 6)))
    direct(t, 0x6300, 53, mac={'phy-reset-gpios': line(3)}, phy=Phy(reset_assert_us=cells(10)))
    direct(t, 0x6400, 54, mac={'phy-reset-gpios': line(3), 'phy-reset-duration': cells(4294968)})
    direct(t, 0x6500, 55, mac={'phy-reset-gpios': line(3), 'phy-reset-post-delay': cells(4294968)})
    direct(t, 0x6600, 56, phy=Phy(reset_gpios=line(3), reset_assert_us=cells(1, 2)))
    direct(t, 0x6700, 57, mac={'phy-reset-gpios': line(3), 'phy-reset-duration': cells(1, 2)})
    direct(t, 0x6800, 58, mac={'phy-reset-gpios': cells(GPIO_PHANDLE, 3)})
    t.end()
    t.end()
    return t.finish()


def main():
    output = Path(sys.argv[1])
    (output / 'ethernet.dtb').write_bytes(build())


if __name__ == '__main__':
    main()
