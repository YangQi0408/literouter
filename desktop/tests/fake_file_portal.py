"""Private FileChooser portal: deterministic selections without the user's desktop."""
import json
import pathlib
import sys

import gi
gi.require_version("Gio", "2.0")
from gi.repository import Gio, GLib

work = pathlib.Path(sys.argv[1])
xml = """<node><interface name="org.freedesktop.portal.FileChooser">
<property name="version" type="u" access="read"/>
<method name="OpenFile"><arg type="s" direction="in"/><arg type="s" direction="in"/>
<arg type="a{sv}" direction="in"/><arg type="o" direction="out"/></method>
<method name="SaveFile"><arg type="s" direction="in"/><arg type="s" direction="in"/>
<arg type="a{sv}" direction="in"/><arg type="o" direction="out"/></method>
</interface></node>"""


def method(connection, sender, path, interface, name, parameters, invocation):
    _, _, options = parameters.unpack()
    handle = "/org/freedesktop/portal/desktop/request/" + sender[1:].replace(".", "_")
    handle += "/" + options["handle_token"]
    if options.get("directory"):
        # A directory picker answers with a directory URI, not a JSON file.
        # The caller creates `plugin-src`; returning a file here would make
        # HuxerUI reject the reference as the wrong type.
        selected = work / "plugin-src"
    else:
        selected = work / ("import.json" if name == "OpenFile"
                           else options.get("current_name", "export.json"))
    with (work / "portal.jsonl").open("a") as log:
        log.write(json.dumps({"method": name, "file": str(selected)}) + "\n")
    invocation.return_value(GLib.Variant("(o)", (handle,)))

    def respond():
        connection.emit_signal(sender, handle, "org.freedesktop.portal.Request", "Response",
                               GLib.Variant("(ua{sv})", (0, {
                                   "uris": GLib.Variant("as", [selected.as_uri()])})))
        return False
    GLib.timeout_add(100, respond)


loop = GLib.MainLoop()
node = Gio.DBusNodeInfo.new_for_xml(xml)


def on_bus(connection, name):
    connection.register_object("/org/freedesktop/portal/desktop", node.interfaces[0], method,
                               lambda *args: GLib.Variant("u", 4), None)


Gio.bus_own_name(Gio.BusType.SESSION, "org.freedesktop.portal.Desktop", Gio.BusNameOwnerFlags.NONE,
                 on_bus, lambda *args: print("ready", flush=True), lambda *args: loop.quit())
loop.run()
