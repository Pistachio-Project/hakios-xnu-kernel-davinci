#!/usr/bin/env python3
"""The speaker's effect chain at each level of boot-arg speaker_chain=N (init/init.c; root26-darwin.sh runs `make`).

  speaker_chain.py make VAD OUT   OUT/1, OUT/2, OUT/3: the six n104_speaker_*.austrip of VAD (iOS's
                                  Library/Audio/Tunings/N104/VAD, from the IPSW's rootfs) with 'bypass' set
  speaker_chain.py selftest       assert-based checks on a made-up chain (no file of Apple's needed)

Only the 'bypass' flags change. Each file is Apple's plist as it is, with the effects of the level set to 1 and
every other key as it was. Nothing of Apple's is written into the repository. The files of VAD that are not in
OUT are not copied: init binds OUT/N over VAD as a union (MNT_UNION, as /flash/bin), so they show through from
the system volume. The measurement strip (n104_speaker_measurement) is never touched.

Levels (the effect's displayname is 'Apple: NAME'):
  1  AUSpeakerProtectionV3 bypassed (Apple's software excursion limit; the amplifier's own TFA protection stays).
  2  and the effects made for the iPhone 11's own hardware (N104): AUXTC, AUVirtualBass, AUMeisterStueck,
     AUBuzzKill, AURotationShading, the first AUToneMeister.
  3  everything but the four kept: AULoudnessNormalizer (named "d4x AULN -11 vol upward taper2": a level target,
     a guess from the name), AUDCBlocker (DC blocker, a guess at a low cut), AUControlFreak (kept on the brief's
     word; a guess that it limits peaks from its name), AUVolume (its data has pre-gain, ceiling and clip keys).
     Also bypassed at 3, beyond 2: AUToneMeister~2, AUVariableEQV2, AUEarPlug (no level evidence in its data: a
     guess), and AUMozartCompressorSingleBand, already bypassed by Apple.

What can make a sound louder when bypassed: the limiters and compressors (AUSpeakerProtectionV3, AUMeisterStueck)
and the filters, which here mostly cut: AUBuzzKill (up to about 26 dB at 730 Hz), the first AUToneMeister (about
11 dB at 3.9 kHz) and AUToneMeister~2 (about 5 dB at 775 Hz), as their numbers read. So levels 2 and 3 are first
heard at a low volume. AULoudnessNormalizer is kept at 3: it only raises quiet sound, so bypassing it
would make quiet sound quieter, not louder.
"""
import copy
import os
import plistlib
import sys

PREFIX = 'Apple: '
SPEAKER = ['n104_speaker_general', 'n104_speaker_movie', 'n104_speaker_ringtone', 'n104_speaker_alarm',
           'n104_speaker_latenight_general', 'n104_speaker_latenight_movie']
EFFECTS = {
    'AULoudnessNormalizer', 'AUDCBlocker', 'AUVirtualBass', 'AUMozartCompressorSingleBand', 'AURotationShading',
    'AUXTC', 'AUToneMeister', 'AUVariableEQV2', 'AUMeisterStueck', 'AUToneMeister~2', 'AUBuzzKill',
    'AUControlFreak', 'AUEarPlug', 'AUVolume', 'AUSpeakerProtectionV3',
}
KEEP3 = {'AULoudnessNormalizer', 'AUDCBlocker', 'AUControlFreak', 'AUVolume'}
LEVEL = {
    1: {'AUSpeakerProtectionV3'},
    2: {'AUSpeakerProtectionV3', 'AUXTC', 'AUVirtualBass', 'AUMeisterStueck', 'AUBuzzKill', 'AURotationShading',
        'AUToneMeister'},
    3: EFFECTS - KEEP3,
}


def apple_name(effect):
    d = effect['displayname']
    if not d.startswith(PREFIX):
        sys.exit('speaker_chain: effect %r is not Apple\'s' % d)
    return d[len(PREFIX):]


def make_variant(plist, level):
    """A copy of one speaker plist with LEVEL[level] bypassed; refuses a chain with other effects than expected."""
    out = copy.deepcopy(plist)
    for strip in out['strips']:
        names = [apple_name(e) for e in strip['effects']]
        if set(names) != EFFECTS or len(names) != len(EFFECTS):
            sys.exit('speaker_chain: %s: effects %s, expected %s' % (
                plist.get('name'), sorted(names), sorted(EFFECTS)))
        for e in strip['effects']:
            if e['bypass'] not in (0, 1):
                sys.exit('speaker_chain: %s: bypass of %s is %r' % (plist.get('name'), apple_name(e), e['bypass']))
            if apple_name(e) in LEVEL[level]:
                e['bypass'] = 1
    return out


def make(vad, out):
    for level in sorted(LEVEL):
        d = os.path.join(out, str(level))
        os.makedirs(d, exist_ok=True)
        total = 0
        for name in SPEAKER:
            src = os.path.join(vad, name + '.austrip')
            if not os.path.isfile(src):
                sys.exit('speaker_chain: no %s' % src)
            with open(src, 'rb') as f:
                variant = make_variant(plistlib.load(f), level)
            data = plistlib.dumps(variant, fmt=plistlib.FMT_BINARY)
            with open(os.path.join(d, name + '.austrip'), 'wb') as f:
                f.write(data)
            total += len(data)
        print('speaker_chain: level %d: %d files, %d bytes (bypass: %s)' % (
            level, len(SPEAKER), total, ' '.join(sorted(LEVEL[level]))))


def selftest():
    def chain(effects):
        return {'name': 'fake', 'displayname': 'fake', 'strips': [{'effects': effects}]}

    def effect(name, bypass=0):
        return {'bypass': bypass, 'displayname': PREFIX + name, 'aupreset': {'data': name.encode()}, 'unit': {'type': 1}}

    src = chain([effect(n, 1 if n == 'AUMozartCompressorSingleBand' else 0) for n in sorted(EFFECTS)])
    for level in (1, 2, 3):
        v = make_variant(src, level)
        flags = {apple_name(e) for e in v['strips'][0]['effects'] if e['bypass'] == 1}
        assert flags == LEVEL[level] | {'AUMozartCompressorSingleBand'}, (level, flags)
        for a, b in zip(src['strips'][0]['effects'], v['strips'][0]['effects']):
            assert a['aupreset'] == b['aupreset'] and a['unit'] == b['unit'] and a['displayname'] == b['displayname']
        assert plistlib.loads(plistlib.dumps(v, fmt=plistlib.FMT_BINARY)) == v
    assert all(e['bypass'] == 0 for e in src['strips'][0]['effects'] if apple_name(e) != 'AUMozartCompressorSingleBand')
    assert 'AUVolume' not in LEVEL[3] and 'AUSpeakerProtectionV3' in LEVEL[3]
    # a chain missing an expected effect, or with an unknown one, is refused
    missing = chain([effect(n) for n in sorted(EFFECTS - {'AUVolume'})])
    unknown = chain([effect(n) for n in sorted(EFFECTS)] + [effect('AUNew')])
    for bad in (missing, unknown):
        try:
            make_variant(bad, 3)
        except SystemExit:
            continue
        raise AssertionError('a chain with other effects than the expected ones was accepted')
    print('speaker_chain: selftest ok')


if __name__ == '__main__':
    if sys.argv[1:] == ['selftest']:
        selftest()
    elif len(sys.argv) == 4 and sys.argv[1] == 'make':
        make(sys.argv[2], sys.argv[3])
    else:
        sys.exit(__doc__)
