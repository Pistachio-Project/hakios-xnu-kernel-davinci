#!/usr/bin/env python3
"""tools/ipa.py on the host: the Mach-O reader (the same rules as components/files/macho_check.h, which workbench/
install_check_test.c runs), the refusals before anything is sent, and the .ipa unpacking. Nothing is signed or sent:
rcodesign and the phone are not needed here."""
import io
import os
import plistlib
import struct
import sys
import tempfile
import zipfile
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'tools'))
import ipa  # noqa: E402

failures = []


def check(cond, what):
    if not cond:
        failures.append(what)
        print(f'FAIL: {what}', file=sys.stderr)


def macho(cryptid=0, crypt=True, signed=True, team=True, fat=False, x86_only=False):
    """a thin arm64 Mach-O (or a fat one, its arm64 slice at 0x4000), built from the formats' own fields"""
    b = bytearray(1024)
    n = 32
    struct.pack_into('<IIIII', b, 0, 0xFEEDFACF, 0x0100000C, 0, 2, 0)
    ncmds = 0
    if crypt:
        struct.pack_into('<IIIIII', b, n, 0x2C, 24, 0, 0, cryptid, 0)
        n += 24
        ncmds += 1
    if signed:
        struct.pack_into('<II', b, n, 0x1D, 16)
        struct.pack_into('<II', b, n + 8, 256, 128)
        n += 16
        ncmds += 1
        # the superblob at 256: a CodeDirectory at 28 (its team text at 56 from it) and the entitlements at 100
        ents = (b'<?xml version="1.0"?><plist version="1.0"><dict><key>application-identifier</key>'
                b'<string>ABCDE12345.com.example.app</string></dict></plist>')
        struct.pack_into('>III', b, 256, 0xFADE0CC0, 0, 2)
        struct.pack_into('>II', b, 268, 0, 28)
        struct.pack_into('>II', b, 276, 5, 100)
        struct.pack_into('>III', b, 284, 0xFADE0C02, 52, 0x20200 if team else 0x20100)
        struct.pack_into('>I', b, 284 + 48, 56 if team else 0)
        if team:
            b[340:351] = b'ABCDE12345\0'
        struct.pack_into('>II', b, 356, 0xFADE7171, 8 + len(ents))
        b[364:364 + len(ents)] = ents
    struct.pack_into('<II', b, 16, ncmds, n - 32)
    slice_ = bytes(b)
    if not fat:
        return slice_
    out = bytearray(0x4000 + len(slice_))
    struct.pack_into('>IIIIII', out, 0, 0xCAFEBABE, 1, 0x01000007 if x86_only else 0x0100000C, 0, 0x4000, len(slice_))
    out[0x4000:] = slice_
    return bytes(out)


def write(path, data):
    path.write_bytes(data)
    return path


def scenarios(d):
    d = Path(d)
    check(ipa.macho_info(write(d / 'ok', macho()))[:2] == ('ok', 0), 'clean arm64 file with a team is ok')
    check(ipa.macho_info(write(d / 'enc', macho(cryptid=1)))[:2] == ('encrypted', 1), 'cryptid 1 is encrypted')
    check(ipa.macho_info(write(d / 'fenc', macho(cryptid=1, fat=True)))[:2] == ('encrypted', 1), 'fat slice cryptid 1')
    check(ipa.macho_info(write(d / 'fok', macho(fat=True)))[:2] == ('ok', 0), 'fat clean slice is ok')
    check(ipa.macho_info(write(d / 'nt', macho(team=False)))[:2] == ('no-team', 0), 'no team identifier')
    check(ipa.macho_info(write(d / 'unsigned', macho(signed=False)))[:2] == ('no-team', 0), 'unsigned is no-team')
    check(ipa.macho_info(write(d / 'x86', macho(fat=True, x86_only=True)))[0] == 'not-macho', 'no arm64 slice')
    check(ipa.macho_info(write(d / 'txt', b'#!/bin/sh\n'))[0] == 'not-macho', 'a script is not Mach-O')
    check(ipa.macho_info(d / 'missing')[0] == 'not-macho', 'a missing file')
    ents = ipa.macho_info(d / 'ok')[2]
    check(ents is not None and 'ABCDE12345.com.example.app' in ents, 'entitlements read from the signature')
    check(ipa.team_of(ents) == 'ABCDE12345', 'team from the application-identifier prefix')
    check(ipa.team_of(None) == ipa.DEFAULT_TEAM, 'no entitlements: the default team')


def ipa_file(path, members, symlink=None):
    with zipfile.ZipFile(path, 'w') as z:
        for name, data in members.items():
            z.writestr(name, data)
        if symlink:
            info = zipfile.ZipInfo(symlink)
            info.external_attr = (0o120777) << 16
            z.writestr(info, 'target')
    return path


def app_members(exe_data, extra=None):
    info = {'CFBundleExecutable': 'Test', 'CFBundleIdentifier': 'com.example.test', 'UISupportedDevices': ['iPhone12,1']}
    members = {'Payload/Test.app/Info.plist': plistlib.dumps(info, fmt=plistlib.FMT_BINARY),
               'Payload/Test.app/Test': exe_data}
    members.update(extra or {})
    return members


def ipas(d):
    d = Path(d)
    check(ipa.main(['ipa.py', 'check', str(ipa_file(d / 'enc.ipa', app_members(macho(cryptid=1))))]) == 1,
          'an encrypted app is refused by check')
    check(ipa.main(['ipa.py', 'check', str(ipa_file(d / 'good.ipa', app_members(macho(team=False))))]) == 0,
          'an unsigned-team app is not refused by check (prepare signs it)')
    check(ipa.main(['ipa.py', 'check', str(ipa_file(d / 'link.ipa', app_members(macho()), symlink='Payload/Test.app/L'))]) == 1,
          'a symbolic link in the archive is refused')
    check(ipa.main(['ipa.py', 'check', str(ipa_file(d / 'slip.ipa', {'../evil': 'x', **app_members(macho())}))]) == 1,
          'an entry that leaves the archive is refused')
    check(ipa.main(['ipa.py', 'check', str(ipa_file(d / 'empty.ipa', {'README': 'x'}))]) == 1, 'no Payload is refused')
    try:
        ipa.check_app(ipa.unpack(d / 'enc.ipa', tempfile.mkdtemp(dir=d)))
        check(False, 'check_app raises for an encrypted executable')
    except ipa.Refused as e:
        check('cryptid 1' in str(e) and 'FairPlay' in str(e), 'the refusal says cryptid and FairPlay')
    work = tempfile.mkdtemp(dir=d)
    app = ipa.unpack(ipa_file(d / 'strip.ipa', app_members(macho(), {'Payload/Test.app/SC_Info/Test.sinf': 'x'})), work)
    ipa.strip_for_phone(app)
    with open(app / 'Info.plist', 'rb') as f:
        info = plistlib.load(f)
    check('UISupportedDevices' not in info and not (app / 'SC_Info').exists(), 'SC_Info and UISupportedDevices are taken out')
    os.environ['PATH'] = str(d / 'nothing')
    try:
        ipa.prepare(d / 'good.ipa', d / 'out')
        check(False, 'prepare needs rcodesign')
    except ipa.Refused as e:
        check('rcodesign is needed' in str(e), 'prepare says it needs rcodesign')


def main():
    with tempfile.TemporaryDirectory() as d:
        scenarios(d)
        ipas(d)
    for f in failures:
        print(f, file=sys.stderr)
    print('ipa_test: ' + ('FAILED' if failures else 'ok'))
    return 1 if failures else 0


if __name__ == '__main__':
    sys.exit(main())
