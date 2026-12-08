"""Decodes a tracker sighting log saved by the page (whole 4096-byte sectors, in any order), from the format in
design/tracker-log.md, and prints a summary; --csv writes every sighting.

    py tools/tracker_log.py trackers-....bin [--csv out.csv]
"""
import argparse
import csv
import struct
import sys
from collections import Counter, defaultdict

SECTOR = 4096
FL_RUN, FL_NETJUMP, FL_COMPANY, FL_NAMES = 0x10, 0x20, 0x40, 0x80
FL2_RENUM = 0x01


class End(Exception):
    """Ran out of what's there."""


class Reserved(Exception):
    """A value that's never written: cut short, or damaged."""


class Bits:
    def __init__(self, b, pos):
        self.b, self.pos, self.end = b, pos * 8, len(b) * 8

    def read(self, n):
        if self.pos + n > self.end:
            raise End()
        v = 0
        for _ in range(n):
            v = v << 1 | (self.b[self.pos >> 3] >> (7 - (self.pos & 7))) & 1
            self.pos += 1
        return v

    def pad(self):
        self.pos = (self.pos + 7) & ~7

    def rest_ones(self):
        p = self.pos
        while p < self.end and p & 7:
            if not (self.b[p >> 3] >> (7 - (p & 7))) & 1:
                return False
            p += 1
        return all(x == 0xFF for x in self.b[p >> 3:])


def header(b):
    seq, frac_off, local, off, rate, f, f2, lookback, n = struct.unpack_from('<IHIqbBBBH', b, 0)
    if seq in (0, 0xFFFFFFFF) or rate == 0:
        return None
    s = struct.unpack_from('<%dH' % n, b, 24)
    relist, = struct.unpack_from('<H', b, 24 + 2 * n)
    return dict(seq=seq, frac_off=frac_off, local=local, off=off, frame_ms=1000 / rate if rate > 0 else -rate * 1000,
                p=f & 15, run=bool(f & FL_RUN), netjump=bool(f & FL_NETJUMP), company=bool(f & FL_COMPANY),
                names=bool(f & FL_NAMES), renumbered=bool(f2 & FL2_RENUM), lookback=lookback, set=list(s),
                relist=relist, relist_at=26 + 2 * n)


def read_def(r, h):
    a = [r.read(8) for _ in range(6)]
    if all(x == 255 for x in a):
        raise Reserved('all-ones address')
    d = dict(addr=':'.join('%02X' % x for x in reversed(a)), random=r.read(1) == 1)
    d['rotating'] = d['random'] and (a[5] >> 6) != 3
    p = r.read(4)
    d['connectable'], d['scannable'], d['directed'], d['legacy'] = bool(p & 8), bool(p & 4), bool(p & 2), bool(p & 1)
    if h['company']:
        d['company'] = r.read(16)
    if h['names']:
        d['name'] = bytes(r.read(8) for _ in range(r.read(4))).decode('latin-1')
    return d


def decode(sectors, drop_last=True):
    hs = sorted(((h, b) for b in sectors for h in [header(b)] if h), key=lambda x: x[0]['seq'])
    out = dict(frames=[], defs={}, runs=[], errors=[], sectors=len(hs), expected=0, max_set=0, max_entries=0,
               relisted=0, unknown=set())
    run = None
    for k, (h, b) in enumerate(hs):
        nxt = hs[k + 1][0] if k + 1 < len(hs) else None
        if h['run'] or not run or run['last_seq'] != h['seq'] - 1:
            run = dict(n=len(out['runs']) + 1, start=h['local'] + h['off'], end=None, frames=0, started_mid=not h['run'])
            out['runs'].append(run)
            defs = {}
        elif h['renumbered']:
            defs = {}
        run['last_seq'] = h['seq']
        r = Bits(b, h['relist_at'])
        cur, in_set, fnum = list(h['set']), set(h['set']), 0
        nframes = (round(((nxt['local'] - h['local']) & 0xFFFFFFFF) / h['frame_ms'])
                   if nxt and nxt['seq'] == h['seq'] + 1 and not nxt['run'] and not nxt['renumbered'] else None)
        if nframes is not None:
            out['expected'] += nframes
        before = len(out['frames'])

        def key(idx):
            return defs[idx]['addr'] if idx in defs else '%d.%d' % (run['n'], idx)
        try:
            for _ in range(h['relist']):
                idx = r.read(16)
                if idx == 0xFFFF:
                    raise Reserved('index 0xFFFF')
                d = read_def(r, h)
                defs[idx] = out['defs'][d['addr']] = d
                out['relisted'] += 1
            r.pad()
            while nframes is None or fnum < nframes:
                if nframes is None and r.rest_ones():
                    break
                heard = [r.read(1) == 0 for _ in cur]
                adds, f = [], dict(run=run['n'], seq=h['seq'], heard=[], frac=None)
                if r.read(1) == 0:
                    n = r.read(4) + 1
                    out['max_entries'] = max(out['max_entries'], n)
                    for _ in range(n):
                        idx = r.read(16)
                        if idx == 0xFFFF:
                            raise Reserved('index 0xFFFF')
                        if r.read(1):
                            d = read_def(r, h)
                            defs[idx] = out['defs'][d['addr']] = d
                        if idx not in in_set:
                            v = r.read(8)
                            if v & 127 in (0, 127):
                                raise Reserved('sighting %d on an add' % v)
                            adds.append(idx)
                            f['heard'].append((idx, -(v & 127), bool(v & 128)))
                gone = set()
                for idx, hd in zip(cur, heard):
                    if hd:
                        v = r.read(8)
                        if not v:
                            gone.add(idx)
                        elif v & 127 == 127:
                            raise Reserved('sighting 127')
                        else:
                            f['heard'].append((idx, -(v & 127), bool(v & 128)))
                fnum += 1
                fo, p = h['frac_off'], h['p']
                if p != 15 and fo != 0xFFFF and (fnum == fo or (fnum > fo and (fnum - fo) % (1 << p) == 0)):
                    v = r.read(7)
                    if v == 127:
                        raise End()
                    if v > 100:
                        raise Reserved('scan fraction %d' % v)
                    f['frac'] = v
                    r.pad()
                cur = [x for x in cur if x not in gone] + adds
                in_set = set(cur)
                out['max_set'] = max(out['max_set'], len(cur))
                f['local'] = h['local'] + (fnum - 1) * h['frame_ms']
                f['t'] = f['local'] + h['off']
                f['heard'] = [(key(i), i, v, m) for i, v, m in f['heard']]
                for _, i, _, _ in f['heard']:
                    if i >= 256 and i not in defs:
                        out['unknown'].add('%d.%d' % (run['n'], i))
                out['frames'].append(f)
                run['frames'] += 1
                run['end'] = f['t'] + h['frame_ms']
        except Reserved as e:
            out['errors'].append('sector %d, frame %d: %s' % (h['seq'], fnum + 1, e))
        except End:
            pass
        if nframes is not None and fnum < nframes:
            out['errors'].append('sector %d: %d frames read of %d' % (h['seq'], fnum, nframes))
        if h['netjump']:
            out['errors'].append('sector %d: started after a network time jump of over 5 min (not an error)' % h['seq'])
        if drop_last and nframes is None and nxt and len(out['frames']) > before:
            out['frames'].pop()
            run['frames'] -= 1
    return out


def hms(ms):
    s = round(ms / 1000)
    return '%dh%02dm%02ds' % (s // 3600, s // 60 % 60, s % 60)


def summary(d):
    L = ['%d sectors, %d run(s), %d frames%s' % (d['sectors'], len(d['runs']), len(d['frames']),
                                                (' (sectors with a known end: %d expected)' % d['expected']) if d['expected'] else '')]
    for r in d['runs']:
        L.append('  run %d: %d frames, %s%s' % (r['n'], r['frames'], hms((r['end'] or r['start']) - r['start']),
                                               ' (its start not in this log)' if r['started_mid'] else ''))
    defs = list(d['defs'].values())
    L.append('nodes defined: %d (public %d, random static %d, rotating %d)%s%s' % (
        len(defs), sum(not x['random'] for x in defs), sum(x['random'] and not x['rotating'] for x in defs),
        sum(x['rotating'] for x in defs), '; %d heard with no definition in this log' % len(d['unknown']) if d['unknown'] else '',
        '; %d re-listed in headers' % d['relisted'] if d['relisted'] else ''))
    co = Counter('%04X' % x['company'] for x in defs if 'company' in x)
    if co:
        L.append('  by company id: ' + ', '.join('%s %d' % kv for kv in co.most_common(10)))
    hn = [len(f['heard']) for f in d['frames']]
    if hn:
        L.append('heard per frame: mean %.1f, max %d; set up to %d; entries in a frame up to %d' % (
            sum(hn) / len(hn), max(hn), d['max_set'], d['max_entries']))
    fr = [f['frac'] for f in d['frames'] if f['frac'] is not None]
    if fr:
        L.append('scan fractions (%d): min %d %%, mean %d %%, max %d %%' % (len(fr), min(fr), round(sum(fr) / len(fr)), max(fr)))
    per = defaultdict(list)
    for f in d['frames']:
        for k, _, v, _ in f['heard']:
            per[k].append(v)
    L.append('most heard (frames, mean and best dBm):')
    for k, v in sorted(per.items(), key=lambda kv: -len(kv[1]))[:20]:
        L.append('  %-17s %6d  %d / %d' % (k, len(v), round(sum(v) / len(v)), max(v)))
    if d['errors']:
        L.append('problems:')
        L += ['  ' + e for e in d['errors'][:30]]
    return '\n'.join(L)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('file')
    ap.add_argument('--csv', help='write every sighting: run, network ms, local ms, address or run.index, dBm, more than once')
    a = ap.parse_args()
    data = open(a.file, 'rb').read()
    d = decode([data[i:i + SECTOR] for i in range(0, len(data) - SECTOR + 1, SECTOR)])
    print(summary(d))
    if a.csv:
        with open(a.csv, 'w', newline='') as fh:
            w = csv.writer(fh)
            w.writerow(['run', 'net_ms', 'local_ms', 'node', 'dbm', 'multi'])
            for f in d['frames']:
                for k, _, v, m in f['heard']:
                    w.writerow([f['run'], int(f['t']), int(f['local']), k, v, int(m)])
    return 0


if __name__ == '__main__':
    sys.exit(main())
