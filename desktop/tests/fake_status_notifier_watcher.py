#!/usr/bin/env python3
"""A minimal org.kde.StatusNotifierWatcher, for the tray test.

Why this exists: the tray test needs a session where an icon *can* be shown and
a session where it cannot, and it must not disturb the operator's own panel by
registering icons into it. A private dbus-daemon gives isolation but has no
watcher, so the "tray available" case would fail for a reason that has nothing
to do with the application.

This implements only what the application actually calls: the
IsStatusNotifierHostRegistered property (read through org.freedesktop.DBus.Properties)
and RegisterStatusNotifierItem. Everything else in the real interface is absent
on purpose — an unused stub would suggest coverage this file does not provide.

Usage: DBUS_SESSION_BUS_ADDRESS=... python3 fake_status_notifier_watcher.py
It prints "ready" once the name is owned, then runs until killed.
"""

import sys

import gi

gi.require_version("Gio", "2.0")
from gi.repository import Gio, GLib  # noqa: E402

WATCHER_NAME = "org.kde.StatusNotifierWatcher"
WATCHER_PATH = "/StatusNotifierWatcher"
WATCHER_IFACE = "org.kde.StatusNotifierWatcher"

INTROSPECTION = """
<node>
  <interface name="org.kde.StatusNotifierWatcher">
    <method name="RegisterStatusNotifierItem">
      <arg type="s" direction="in" name="service"/>
    </method>
    <method name="RegisterStatusNotifierHost">
      <arg type="s" direction="in" name="service"/>
    </method>
    <property name="RegisteredStatusNotifierItems" type="as" access="read"/>
    <property name="IsStatusNotifierHostRegistered" type="b" access="read"/>
    <property name="ProtocolVersion" type="i" access="read"/>
  </interface>
</node>
"""

items: list[str] = []
host_registered = True  # A panel is pretending to exist, which is the case under test.


def on_method(_connection, _sender, _path, _iface, method, parameters, invocation):
    if method == "RegisterStatusNotifierItem":
        service = parameters.unpack()[0]
        # The spec allows registering either a bus name or an object path. For a
        # path the item lives on the caller's own connection, so the recorded
        # entry has to be sender-qualified — that is what a panel does, and what
        # the test then calls.
        if service.startswith("/"):
            service = f"{invocation.get_sender()}{service}"
        if service not in items:
            items.append(service)
        invocation.return_value(None)
    elif method == "RegisterStatusNotifierHost":
        invocation.return_value(None)
    else:
        invocation.return_error_literal(
            Gio.dbus_error_quark(), Gio.DBusError.UNKNOWN_METHOD, method
        )


def on_get_property(_connection, _sender, _path, _iface, prop):
    if prop == "RegisteredStatusNotifierItems":
        return GLib.Variant("as", items)
    if prop == "IsStatusNotifierHostRegistered":
        return GLib.Variant("b", host_registered)
    if prop == "ProtocolVersion":
        return GLib.Variant("i", 0)
    return None


def main() -> int:
    node = Gio.DBusNodeInfo.new_for_xml(INTROSPECTION)
    loop = GLib.MainLoop()

    def on_bus(connection, _name):
        connection.register_object(
            WATCHER_PATH,
            node.interfaces[0],
            on_method,
            on_get_property,
            None,
        )
        print("ready", flush=True)

    Gio.bus_own_name(
        Gio.BusType.SESSION,
        WATCHER_NAME,
        Gio.BusNameOwnerFlags.NONE,
        on_bus,
        None,
        lambda *_: loop.quit(),
    )
    try:
        loop.run()
    except KeyboardInterrupt:
        pass
    return 0


if __name__ == "__main__":
    sys.exit(main())
