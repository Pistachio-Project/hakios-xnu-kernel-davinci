#!/usr/bin/env python3
"""An application of your own, or open source, installed on the phone as iOS installs one (components/files/install.m).

  ipa.py check SRC                  what the phone would refuse: an encrypted executable (cryptid != 0, an App Store
                                    app), no team identifier in its signature, no arm64 slice
  ipa.py prepare SRC OUTDIR         OUTDIR/NAME.app, ready for installd: SC_Info and UISupportedDevices taken out,
                                    loose Mach-Os and every bundle signed with the team (rcodesign), with the app's
                                    entitlements less Apple's own, the team checked. SRC is not changed
  ipa.py install SRC HOST           prepare, copy to HOST over scp (the phone's SSH server, rc.jobs.ssh), hakios-install
  ipa.py uninstall BUNDLE-ID HOST   hakios-install uninstall, over ssh

SRC is an .ipa file, or a folder with Payload/NAME.app in it, or an NAME.app folder. Needs python3; rcodesign
(github.com/indygreg/apple-platform-rs) for prepare and install; ssh and scp for install and uninstall. The key is
IPA_SSH_KEY, else ../ssh/id_phone beside this checkout (the key of darwin/userland/ssh.sh, never in the repository). The
phone's host key is checked the usual way: accept-new into ~/.ssh/known_hosts, and a changed key is refused.
Team: the team identifier of the app's own signature, else HAKIOSAPPS (the team the device repository's install script
uses). Whether rcodesign's --team-name puts it in the signature is not confirmed here: prepare checks the result itself.

Refusals name the reason and stop before anything is sent. Adapted from lopro104's ios27/install-ipa.sh (hakios_device_
google_sunfish d50c10c, 2026-12-10), with the encrypted and team checks moved to the computer.
"""
import os
import plistlib
import shlex
import shutil
import stat
import struct
import subprocess
import sys
import tempfile
import zipfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
DEFAULT_TEAM = 'HAKIOSAPPS'
CPU_ARM64 = 0x0100000C
CS_SUPERBLOB = 0xFADE0CC0
CS_CODEDIRECTORY = 0xFADE0C02
CS_ENTITLEMENTS_SLOT = 5
CS_ENTITLEMENTS_BLOB = 0xFADE7171
CS_SUPPORTSTEAMID = 0x20200


class Refused(Exception):
    """The phone would refuse this application, or it cannot be prepared: the message says why."""


def macho_info(path):
    """(verdict, cryptid, entitlements) for a file: verdict is 'ok', 'encrypted', 'no-team' or 'not-macho'.
    The same rules as components/files/macho_check.h (which the phone runs too); entitlements are the XML text or None."""
    try:
        with open(path, 'rb') as f:
            head = f.read(8)
            if len(head) < 8:
                return 'not-macho', 0, None
            if struct.unpack('>I', head[:4])[0] == 0xCAFEBABE:
                count = struct.unpack('>I', head[4:8])[0]
                base = None
                for i in range(min(count, 16)):
                    f.seek(8 + 20 * i)
                    cputype, _, offset, _, _ = struct.unpack('>IIIII', f.read(20))
                    if cputype == CPU_ARM64:
                        base = offset
                        break
                if base is None:
                    return 'not-macho', 0, None
            else:
                if struct.unpack('<II', head) != (0xFEEDFACF, CPU_ARM64):
                    return 'not-macho', 0, None
                base = 0
            f.seek(base)
            hdr = f.read(32)
            if len(hdr) < 32:
                return 'not-macho', 0, None
            ncmds = struct.unpack('<I', hdr[16:20])[0]
            at, cryptid, cs = base + 32, 0, None
            for _ in range(ncmds):
                f.seek(at)
                cmd, size = struct.unpack('<II', f.read(8))
                if size < 8:
                    return 'not-macho', 0, None
                if cmd in (0x21, 0x2C):
                    f.seek(at)
                    cryptid = struct.unpack('<I', f.read(20)[16:20])[0]
                elif cmd == 0x1D:
                    f.seek(at + 8)
                    cs = base + struct.unpack('<I', f.read(4))[0]
                at += size
            if cryptid:
                return 'encrypted', cryptid, None
            signature = code_signature(f, cs)
            if signature is None or not signature['team']:
                return 'no-team', 0, signature and signature['entitlements']
            return 'ok', 0, signature['entitlements']
    except OSError:
        return 'not-macho', 0, None


def code_signature(f, cs):
    """{'team': bool, 'entitlements': text or None} from the superblob at offset CS, or None when there is none."""
    if cs is None:
        return None
    f.seek(cs)
    head = f.read(12)
    if len(head) < 12 or struct.unpack('>I', head[:4])[0] != CS_SUPERBLOB:
        return None
    result = {'team': False, 'entitlements': None}
    for i in range(min(struct.unpack('>I', head[8:12])[0], 8)):
        f.seek(cs + 12 + 8 * i)
        kind, offset = struct.unpack('>II', f.read(8))
        f.seek(cs + offset)
        blob = f.read(8)
        if len(blob) < 8:
            continue
        magic, length = struct.unpack('>II', blob)
        if kind == 0 and magic == CS_CODEDIRECTORY:
            f.seek(cs + offset)
            cd = f.read(52)
            version = struct.unpack('>I', cd[8:12])[0]
            team_at = struct.unpack('>I', cd[48:52])[0]
            result['team'] = version >= CS_SUPPORTSTEAMID and team_at != 0
        if kind == CS_ENTITLEMENTS_SLOT and magic == CS_ENTITLEMENTS_BLOB:
            f.seek(cs + offset + 8)
            result['entitlements'] = f.read(length - 8).decode('utf-8', 'replace')
    return result


def macho_files(app):
    """every regular file of the bundle that starts as a Mach-O (or fat) file"""
    for path in sorted(app.rglob('*')):
        if path.is_file() and not path.is_symlink():
            with open(path, 'rb') as f:
                if f.read(4) in (b'\xcf\xfa\xed\xfe', b'\xca\xfe\xba\xbe'):
                    yield path


def unpack(src, work):
    """the bundle NAME.app inside WORK, copied from an IPA file or a folder (the source is never changed); raises Refused"""
    src, work = Path(src), Path(work)
    bundle_folder = src.is_dir() and src.name.endswith('.app')
    if bundle_folder:
        shutil.copytree(src, work / src.name, symlinks=True)
    elif src.is_dir():
        if (src / 'Payload').is_dir():
            shutil.copytree(src / 'Payload', work / 'Payload', symlinks=True)
    else:
        with zipfile.ZipFile(src) as z:
            for info in z.infolist():
                if stat.S_ISLNK(info.external_attr >> 16):
                    raise Refused(f'{src.name}: contains the symbolic link {info.filename}; the phone cannot take one')
                if info.filename.startswith('/') or '..' in Path(info.filename).parts:
                    raise Refused(f'{src.name}: the entry {info.filename} leaves the archive')
            z.extractall(work)
    for path in work.rglob('*'):
        if path.is_symlink():
            raise Refused(f'{src.name}: contains the symbolic link {path.relative_to(work)}; the phone cannot take one')
    if bundle_folder:
        apps = [work / src.name]
    else:
        apps = sorted((work / 'Payload').glob('*.app')) if (work / 'Payload').is_dir() else []
    if not apps:
        raise Refused(f'{src}: no Payload/*.app in it')
    for path in apps[0].rglob('*'):
        path.chmod(path.stat().st_mode | stat.S_IRWXU)
    return apps[0]


def check_app(app):
    """raises Refused for an executable the phone refuses for good (encrypted, no arm64 slice); returns the main
    executable's entitlements and whether it is signed without a team (prepare gives it one)"""
    for path in macho_files(app):
        verdict, cryptid, _ = macho_info(path)
        name = path.relative_to(app)
        if verdict == 'encrypted':
            raise Refused(f'{name} is encrypted (cryptid {cryptid}): an App Store app\'s code is FairPlay-encrypted and does '
                          'not run here. Use an app whose code is decrypted, or your own build.')
        if verdict == 'not-macho':
            raise Refused(f'{name} has no arm64 slice')
    verdict, _, entitlements = macho_info(app / read_executable(app))
    return entitlements, verdict == 'no-team'


def strip_for_phone(app):
    """FairPlay's leftovers out; UISupportedDevices out, which lists the models of the iPhone the app was thinned for
    (installd refuses a list that does not name this phone's)"""
    shutil.rmtree(app / 'SC_Info', ignore_errors=True)
    with open(app / 'Info.plist', 'rb') as f:
        info = plistlib.load(f)
    if info.pop('UISupportedDevices', None) is not None:
        with open(app / 'Info.plist', 'wb') as f:
            plistlib.dump(info, f, fmt=plistlib.FMT_BINARY)


def read_executable(app):
    with open(app / 'Info.plist', 'rb') as f:
        info = plistlib.load(f)
    return info['CFBundleExecutable']


def team_of(entitlements):
    try:
        ents = plistlib.loads(entitlements.encode('utf-8')) if entitlements else {}
    except (ValueError, plistlib.InvalidFileException):
        ents = {}
    team = isinstance(ents, dict) and (ents.get('com.apple.developer.team-identifier') or
                                       ents.get('application-identifier', '').partition('.')[0])
    return team or DEFAULT_TEAM


def prepare(src, outdir):
    """OUTDIR/NAME.app, signed; raises Refused"""
    if shutil.which('rcodesign') is None:
        raise Refused('rcodesign is needed (github.com/indygreg/apple-platform-rs): it signs each bundle with the team')
    work = tempfile.mkdtemp(prefix='hakios-ipa-')
    try:
        app = unpack(src, work)
        strip_for_phone(app)
        main_ents, _ = check_app(app)
        team = team_of(main_ents)
        bundles = [p for p in app.rglob('*') if p.is_dir() and p.suffix in ('.appex', '.framework', '.app', '.xpc', '.bundle')]
        bundles.append(app)
        mains = {bundle_executable(b) for b in bundles} - {None}
        # a loose Mach-O (a dylib beside the bundles') is signed on its own: the bundles are signed with --exclude '**',
        # which leaves the files nested in them as they are
        for path in macho_files(app):
            if path not in mains:
                rcodesign(['--team-name', team], path, path.name)
        for bundle in sorted(bundles, key=lambda p: len(p.parts), reverse=True):
            sign_bundle(bundle, team, work)
        outdir = Path(outdir)
        outdir.mkdir(parents=True, exist_ok=True)
        shutil.rmtree(outdir / app.name, ignore_errors=True)
        shutil.copytree(app, outdir / app.name, symlinks=False)
    finally:
        shutil.rmtree(work, ignore_errors=True)
    # every executable, not only the main one: an ad hoc one without a team is a platform binary to the kernel
    for path in macho_files(outdir / app.name):
        verdict, _, _ = macho_info(path)
        if verdict != 'ok':
            raise Refused(f'{path.relative_to(outdir / app.name)} is {verdict} after signing'
                          f'{" (rcodesign wrote no team identifier: this build cannot install apps)" if verdict == "no-team" else ""}')
    return outdir / app.name


def bundle_executable(bundle):
    """the path of a bundle's main executable, or None when it has none"""
    info = bundle / 'Info.plist'
    if not info.is_file():
        return None
    with open(info, 'rb') as f:
        executable = plistlib.load(f).get('CFBundleExecutable')
    path = bundle / executable if executable else None
    return path if path is not None and path.is_file() else None


# Apple's own: the kernel refuses them to an app (miniamfi_entitlements.cpp), but the daemons read a signature's list
# themselves (csops), so an app is not signed with them at all
APPLE_ONLY_ENTITLEMENTS = ('platform-application',)


def signing_entitlements(text, team, bundle_id, is_app):
    """the entitlements a bundle is signed with: its own minus Apple's, and for an app or appex the application
    identifier and team that installd wants when they are missing ("Application is missing the application-identifier
    entitlement", installd on iOS 27; whether an ad hoc signature is enough for it is not confirmed here)"""
    try:
        ents = plistlib.loads(text.encode('utf-8')) if text else {}
    except (ValueError, plistlib.InvalidFileException):
        ents = {}
    if not isinstance(ents, dict):
        ents = {}
    ents = {k: v for k, v in ents.items() if k not in APPLE_ONLY_ENTITLEMENTS and not k.startswith('com.apple.private.')}
    if is_app:
        ents.setdefault('application-identifier', f'{team}.{bundle_id}')
        ents.setdefault('com.apple.developer.team-identifier', team)
    return ents


def rcodesign(args, target, name):
    """rcodesign sign ARGS TARGET; raises Refused with its message"""
    try:
        subprocess.run(['rcodesign', 'sign'] + args + [str(target)], check=True, capture_output=True)
    except subprocess.CalledProcessError as e:
        raise Refused(f'rcodesign failed on {name}: {e.stderr.decode(errors="replace").strip()}')


def sign_bundle(bundle, team, scratch):
    """one bundle with code, on its own (rcodesign carries neither the team nor entitlements into nested bundles)"""
    executable = bundle_executable(bundle)
    if executable is None:
        return
    with open(bundle / 'Info.plist', 'rb') as f:
        bundle_id = plistlib.load(f).get('CFBundleIdentifier', '')
    _, _, ents = macho_info(executable)
    args = ['--exclude', '**', '--team-name', team]
    ents = signing_entitlements(ents, team, bundle_id, bundle.suffix in ('.app', '.appex'))
    if ents:
        ents_file = Path(scratch) / f'ents-{abs(hash(str(bundle)))}.plist'
        ents_file.write_bytes(plistlib.dumps(ents, fmt=plistlib.FMT_XML))
        args += ['-e', str(ents_file)]
    rcodesign(args, bundle, bundle.name)


def ssh_opts():
    key = os.environ.get('IPA_SSH_KEY') or str(ROOT.parent / 'ssh' / 'id_phone')
    return ['-i', key, '-o', 'ConnectTimeout=8', '-o', 'StrictHostKeyChecking=accept-new', '-o', 'LogLevel=ERROR']


def ssh_base(host):
    return ['ssh'] + ssh_opts() + [f'root@{host}']


def install(src, host):
    work = tempfile.mkdtemp(prefix='hakios-send-')
    try:
        app = prepare(src, work)
        remote = shlex.quote(f'/private/var/tmp/{app.name}')
        probe = subprocess.run(ssh_base(host) + [f'[ -e {remote} ]']).returncode
        if probe == 255:
            raise Refused(f'cannot reach {host} over ssh (the phone on the network? its SSH server running?)')
        if probe == 0:
            raise Refused(f'{remote} is already on the phone (an interrupted run?): move it away first')
        # (scp -O: the phone's server has no sftp; -r onto an existing folder would nest the bundle, hence the check above)
        ok = False
        try:
            try:
                subprocess.run(['scp', '-O', '-q', '-r', '-p'] + ssh_opts() + [str(app), f'root@{host}:{remote}'], check=True)
            except subprocess.CalledProcessError as e:
                raise Refused(f'scp to {host} failed (exit {e.returncode})') from e
            rc = subprocess.run(ssh_base(host) + [f'/hakios/bin/hakios-install install {remote}']).returncode
            ok = rc == 0
            return rc
        finally:
            if not ok:
                # what was sent must not stay: the next run would refuse it as an interrupted one
                subprocess.run(ssh_base(host) + [f'rm -rf -- {remote}'], capture_output=True)
    finally:
        shutil.rmtree(work, ignore_errors=True)


def main(argv):
    usage = 'usage: ipa.py check SRC | prepare SRC OUTDIR | install SRC HOST | uninstall BUNDLE-ID HOST'
    if len(argv) < 2:
        print(usage, file=sys.stderr)
        return 2
    try:
        cmd = argv[1]
        if cmd == 'check' and len(argv) == 3:
            work = tempfile.mkdtemp(prefix='hakios-check-')
            try:
                app = unpack(argv[2], work)
                _, unsigned = check_app(app)
                print(f'ok: {app.name}: no encrypted or non-arm64 executable'
                      + (' (no team identifier: prepare signs it with one)' if unsigned else ''))
                return 0
            finally:
                shutil.rmtree(work, ignore_errors=True)
        if cmd == 'prepare' and len(argv) == 4:
            print(prepare(argv[2], argv[3]))
            return 0
        if cmd == 'install' and len(argv) == 4:
            return install(argv[2], argv[3])
        if cmd == 'uninstall' and len(argv) == 4:
            return subprocess.run(ssh_base(argv[3]) + [f'/hakios/bin/hakios-install uninstall {shlex.quote(argv[2])}']).returncode
    except Refused as e:
        print(f'ipa.py: {e}', file=sys.stderr)
        return 1
    print(usage, file=sys.stderr)
    return 2


if __name__ == '__main__':
    sys.exit(main(sys.argv))
