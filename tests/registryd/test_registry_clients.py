# Tests for the registry's handling of clients that release a bus name or
# leave the bus.

import dbus
import pytest

DEC_PATH = '/org/a11y/atspi/registry/deviceeventcontroller'
DEC_IFACE = 'org.a11y.atspi.DeviceEventController'
REGISTRY_PATH = '/org/a11y/atspi/registry'
REGISTRY_IFACE = 'org.a11y.atspi.Registry'
ROOT_PATH = '/org/a11y/atspi/accessible/root'
LISTENER_PATH = '/org/a11y/atspi/listeners/0'
WELL_KNOWN_NAME = 'org.a11y.atspi.test.RegistryClient'

KEYS = [(0, 0, 'b', 0), (58, 0, '', 0)]

def register_keystroke_listener(bus, path=LISTENER_PATH, keys=(), mask=0):
    dec = bus.get_object('org.a11y.atspi.Registry', DEC_PATH)
    dec.RegisterKeystrokeListener(path,
                                  dbus.Array([dbus.Struct(k, signature='iisi') for k in keys],
                                             signature='(iisi)'),
                                  dbus.UInt32(mask),
                                  dbus.UInt32(1 << 0),
                                  dbus.Struct((False, False, False), signature='bbb'),
                                  dbus_interface=DEC_IFACE)

def register_event(bus):
    registry = bus.get_object('org.a11y.atspi.Registry', REGISTRY_PATH)
    registry.RegisterEvent('object:state-changed', dbus.Array([], signature='s'),
                           signature='sas', dbus_interface=REGISTRY_IFACE)

def embed(bus):
    root = bus.get_object('org.a11y.atspi.Registry', ROOT_PATH)
    root.Embed(dbus.Struct((bus.get_unique_name(), dbus.ObjectPath(ROOT_PATH)), signature='so'),
               dbus_interface='org.a11y.atspi.Socket')

def register(bus, embedded=True):
    """Registers an event and two keystroke listeners, and embeds the client
    as an application if embedded is true."""
    register_event(bus)
    register_keystroke_listener(bus)
    register_keystroke_listener(bus, keys=KEYS, mask=1 << 2)
    if embedded:
        embed(bus)

def keystroke_listeners_of(bus, name):
    dec = bus.get_object('org.a11y.atspi.Registry', DEC_PATH)
    listeners = dec.GetKeystrokeListeners(dbus_interface=DEC_IFACE)
    return [l for l in listeners if l[0] == name]

def events_of(bus, name):
    registry = bus.get_object('org.a11y.atspi.Registry', REGISTRY_PATH)
    events = registry.GetRegisteredEvents(dbus_interface=REGISTRY_IFACE)
    return [e for e in events if e[0] == name]

def is_desktop_child(bus, name):
    root = bus.get_object('org.a11y.atspi.Registry', ROOT_PATH)
    children = root.GetChildren(dbus_interface='org.a11y.atspi.Accessible')
    return any(c[0] == name for c in children)

def assert_registered(bus, name, embedded=True):
    assert len(events_of(bus, name)) == 1
    assert len(keystroke_listeners_of(bus, name)) == 2
    assert is_desktop_child(bus, name) == embedded

@pytest.mark.parametrize('embedded', [True, False])
def test_releasing_a_well_known_name_keeps_registrations(registry_root, a11y_connection, embedded):
    bus = a11y_connection()
    name = bus.get_unique_name()
    register(bus, embedded)
    assert_registered(bus, name, embedded)

    assert bus.request_name(WELL_KNOWN_NAME, dbus.bus.NAME_FLAG_DO_NOT_QUEUE) == dbus.bus.REQUEST_NAME_REPLY_PRIMARY_OWNER
    assert bus.release_name(WELL_KNOWN_NAME) == dbus.bus.RELEASE_NAME_REPLY_RELEASED

    # The registry handles the bus's NameOwnerChanged signal before this call
    assert_registered(bus, name, embedded)
