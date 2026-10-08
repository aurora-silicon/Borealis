#!/usr/bin/env python3
"""Complete WinPE's Bluetooth COM registrations from a matching Windows donor.

Requires python-hivex. Produces a new SOFTWARE hive; never edits either input.
Runtime DLLs and service/WinRT activation registrations are staged separately.
Both hives must already use the intended Windows directory. No credentials,
device identity, service permissions or unrelated registrations are imported.
"""
import argparse
import json
from pathlib import Path
import shutil

import hivex

DLLS = {
    'microsoft.bluetooth.proxy.dll',
    'windows.devices.bluetooth.dll',
    'windows.internal.devices.bluetooth.dll',
}


def node(hive, path, create=False):
    current = hive.root()
    for name in path.split('/'):
        child = hive.node_get_child(current, name)
        if not child:
            if not create:
                return None
            child = hive.node_add_child(current, name)
        current = child
    return current


def values(hive, current):
    return {hive.value_key(v): hive.value_value(v)
            for v in hive.node_values(current)}


def tree(hive, current):
    return {'values': values(hive, current), 'children': {
        hive.node_name(c): tree(hive, c) for c in hive.node_children(current)}}


def merge(hive, current, source):
    for name, (kind, data) in source['values'].items():
        hive.node_set_value(current, {'key': name, 't': kind, 'value': data})
    for name, child in source['children'].items():
        merge(hive, hive.node_add_child(current, name), child)


def text(value):
    kind, data = value
    return data.decode('utf-16le').rstrip('\0') if kind in (1, 2) else ''


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--donor-software', type=Path, required=True)
    parser.add_argument('--base-software', type=Path, required=True)
    parser.add_argument('--output-software', type=Path, required=True)
    parser.add_argument('--report', type=Path, required=True)
    args = parser.parse_args()
    donor = hivex.Hivex(str(args.donor_software))
    base = hivex.Hivex(str(args.base_software))
    selected, proxies = {}, set()
    for current in donor.node_children(node(donor, 'Classes/CLSID')):
        # Custom marshaled advertisement sections use InProcHandler32, not
        # InprocServer32. Omitting it lets scanning run but drops every callback
        # with REGDB_E_CLASSNOTREG while unmarshaling the section vector.
        for kind in ('InprocServer32', 'InProcHandler32'):
            child = donor.node_get_child(current, kind)
            if not child:
                continue
            dll = text(values(donor, child).get('', (0, b'')))
            if dll.rsplit('\\', 1)[-1].lower() in DLLS:
                name = donor.node_name(current)
                selected['Classes/CLSID/' + name] = tree(donor, current)
                proxies.add(name.lower())
    for current in donor.node_children(node(donor, 'Classes/Interface')):
        child = donor.node_get_child(current, 'ProxyStubClsid32')
        if child and text(values(donor, child).get('', (0, b''))).lower() in proxies:
            selected['Classes/Interface/' + donor.node_name(current)] = tree(donor, current)
    if not selected:
        raise ValueError('Donor has no matching Bluetooth COM registrations')
    added = []
    for path, expected in selected.items():
        existing = node(base, path)
        if existing:
            if tree(base, existing) != expected:
                raise ValueError('Conflicting existing registration: ' + path)
        else:
            added.append(path)
    # Exclusive creation protects both input hives and any earlier candidate.
    with args.output_software.open('xb') as output, args.base_software.open('rb') as source:
        shutil.copyfileobj(source, output)
    target = hivex.Hivex(str(args.output_software), write=True)
    for path in added:
        merge(target, node(target, path, True), selected[path])
    target.commit(None)
    check = hivex.Hivex(str(args.output_software))
    for path, expected in selected.items():
        if tree(check, node(check, path)) != expected:
            raise ValueError('Readback mismatch: ' + path)
    report = {'selected_registrations': len(selected), 'added': added,
              'existing_preserved': len(selected) - len(added),
              'readback_verified': True}
    with args.report.open('x') as out:
        json.dump(report, out, indent=2)
        out.write('\n')
    print(json.dumps(report))


if __name__ == '__main__':
    main()
