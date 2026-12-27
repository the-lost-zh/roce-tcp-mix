#!/usr/bin/env python3
"""Run the same Jakiro controller across Fig. 4, Fig. 13 and four-tenant tests."""
import argparse
import copy
import csv
import hashlib
import json
import re
import statistics
import subprocess
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
BASE = ROOT / 'config/jakiro-sigcomm25'
BINARY = ROOT / 'build/scratch/ns3.40-rdma-simulator'
SETTINGS = ROOT / 'config/jakiro-joint'
FIG4 = ['dhtb', 'stb', 'inter']
FIG13 = [f'{m}x{n}' for m in [2, 3] for n in range(50, 251 if m == 2 else 301, 50)]


def load(f):
    return json.loads(f.read_text())


def matrix():
    for seed in [42, 1, 7]:
        for k in FIG4 + (FIG13 if seed == 42 else ['2x50', '3x300']):
            yield k, seed, False
    for original in [False, True]:
        for n in [2, 8, 16, 64]:
            for seed in ([42, 1, 7] if n == 64 else [42]):
                yield f'4x{n}', seed, original
    for k in ['4x64-wide', '4x2-wide', '4x2-alone', '4x64-alone']:
        yield k, 42, False
    for k in ['inter', '2x50', '3x300']:
        yield k, 42, True


def scenario(k, seed, original):
    key = k if k in FIG4 else 'inter'
    x = load(next(BASE.glob(f'smoke-m2-{key}*.json')))
    p = load(SETTINGS / 'profile.json')
    j, apps = x['jakiroConfig'], x['applicationConfig']
    x['defaultConfig'] = p['defaultConfig']
    j.update(p['meter'])
    x['runtimeConfig']['seed'] = seed
    if k in FIG4:
        def shift(t):
            ms = round(float(t[:-1]) * 1000)
            return t if ms < 100 else f'{100 + (ms - 100) // 15 * 35}ms'
        x['runtimeConfig']['stopTime'] = '205ms'
        for a in apps:
            for key in ['startTime', 'stopTime']:
                if key in a:
                    a[key] = shift(a[key])
            if a['applicationConfig']['SendEnabled']:
                a['applicationConfig']['TrafficSizeBytes'] = 1000000000
        for event in j['events']:
            event['time'] = shift(event['time'])
    else:
        m, n = map(int, k.split('-')[0].split('x'))
        hold = m == 4
        end = '180ms' if hold else '160ms'
        x['runtimeConfig']['stopTime'] = end
        x['inputFile']['topo'] = 'config/jakiro-joint/four.txt'
        # One sender VM per dedicated uplink. Model its aggregate TX ceiling
        # with serialization, not a target-derived per-QP cap.
        tx = '200Gbps' if hold else '160Gbps'
        x['topologyConfig']['linkConfig'][0]['rate'] = tx
        if k.endswith('-wide'):
            x['topologyConfig']['linkConfig'][1]['rate'] = '400Gbps'
        j.update(events=[], vnics=[])
        x['applicationConfig'] = []
        for i, node in enumerate([0, 1, 3, 4][:m]):
            vni = 2001 + i if hold else 2001
            src = f'172.16.2.{11+i}'
            dst = f'172.16.2.{31+i if hold else 31}'
            j['vnics'].append(dict(name=f'S{i+1}', hostNode=node, vni=vni, vip=src, bw=tx))
            if hold or i == 0:
                j['vnics'].append(dict(name=f'R{i+1}', hostNode=2, vni=vni, vip=dst,
                                       bw='50Gbps' if hold else '160Gbps',
                                       roceWeight=1.0, tcpWeight=0.0))
            a = copy.deepcopy(apps[2])
            a.update(nodes=f'[{node}]', stopTime=end)
            a['applicationConfig'].update(LocalVip=src, DestVip=dst, TrafficSizeBytes=1000000000,
                                           CustomMss=3800 if hold else 4096,
                                           ConcurrentFlows=2 if hold and i == 1 else n)
            x['applicationConfig'].append(a)
        if k.endswith('-alone'):
            x['applicationConfig'] = [x['applicationConfig'][1 if n == 2 else 0]]
        x['applicationConfig'].append(apps[-1])
    if not original:
        for item in j['vnics'] + j['events']:
            if item['hostNode'] == 2:
                item.update(p['weights'])
    return x


def fingerprint(x):
    j = x['jakiroConfig']
    weights = sorted({(v['roceWeight'], v['tcpWeight']) for v in j['vnics'] + j['events']
                      if v['hostNode'] == 2})
    spec = [x['defaultConfig'], j['dhtbRootBurstBytes'], j['dhtbMinLeafBurstBytes'],
            weights, j['mtu'], x['topologyConfig']['flowControlConfig']]
    return hashlib.sha256(json.dumps(spec, sort_keys=True).encode()).hexdigest()


def analyze(folder, k, seed, original):
    a = load(folder / (k + '.out'))
    cfg = a['config']
    expected = scenario(k, seed, original)
    for obj in [expected, cfg]:
        obj.pop('outputFile')
        if k not in FIG4:
            if Path(obj['inputFile'].pop('topo')).name != 'four.txt':
                raise ValueError('Unexpected topology')
    if cfg != expected:
        raise ValueError(f'Parameter drift: {folder}/{k}')
    pfc = int(re.search(r'Total PFC pause sent: (\d+)', (folder / (k + '.log')).read_text())[1])
    num = sum(i['applicationConfig'].get('ConcurrentFlows', 0) for i in cfg['applicationConfig'])
    flows = a['flowStatistics']
    if len(flows) != num or any(f['completed'] for f in flows):
        raise ValueError(f'Check flow count or duration: {folder}/{k}')
    windows = [(119, 134), (154, 169), (189, 204)] if k in FIG4 else (
        [(150, 179)] if k.startswith('4x') else [(120, 159)])
    for stage, (left, right) in enumerate(windows, 1):
        for v in a['jakiroStatistics']['vnics']:
            samples = [s for s in v['throughputSeries'] if left*1e6 < s['timeNs'] <= right*1e6]
            if len(samples) != right-left or any(s['windowNs'] != 1000000 for s in samples):
                raise ValueError('Incomplete 1 ms series')
            def rate(key):
                return round(statistics.mean(s[key] for s in samples)/1e9, 4)
            yield dict(case=k, seed=seed, policy='original' if original else 'shared', stage=stage,
                       start_ms=left, end_ms=right, vm=v['name'], host=v['hostNode'],
                       roce_rx=rate('roceRxBps'), tcp_rx=rate('tcpRxBps'),
                       roce_tx=rate('roceTxBps'), tcp_tx=rate('tcpTxBps'),
                       rx_sd=round(statistics.pstdev((s['roceRxBps']+s['tcpRxBps'])/1e9
                                                     for s in samples), 4),
                       local_ce_full=v['qosEcnMarkPkts'], inherited_ce_full=v['innerEcnInheritedPkts'],
                       drops_full=v['qosDropPkts'], pfc_run=pfc, profile=fingerprint(cfg))


def directory(out, seed, original):
    return out / (('original-' if original else 'shared-') + str(seed))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('output', type=Path)
    parser.add_argument('-j', type=int, default=8)
    parser.add_argument('--controls', action='store_true', help='Only rerun capacity and isolated tests')
    parser.add_argument('--analyze', action='store_true', help='Recalculate from saved outputs')
    args = parser.parse_args()
    out = args.output.resolve()
    if not args.analyze:
        out.mkdir(exist_ok=False, parents=True)

    def execute(row):
        k, seed, original = row
        folder = directory(out, seed, original)
        if not args.analyze:
            folder.mkdir(exist_ok=True)
            x = scenario(k, seed, original)
            x['outputFile']['resultFile'] = str(folder / (k + '.out'))
            path = folder / (k + '.json')
            path.write_text(json.dumps(x, indent=2))
            with path.with_suffix('.log').open('w') as log:
                subprocess.run([BINARY, path], stdout=log, stderr=log, cwd=ROOT, check=True)
        return list(analyze(folder, k, seed, original))

    cases = [r for r in matrix() if not args.controls or '-' in r[0]]
    with ThreadPoolExecutor(args.j) as pool:
        rows = [r for group in pool.map(execute, cases) for r in group]
    hashes = {r['profile'] for r in rows if r['policy'] == 'shared'}
    if len(hashes) != 1:
        raise ValueError('Inconsistent controller settings')
    with (out / 'summary.csv').open('w', newline='') as f:
        w = csv.DictWriter(f, fieldnames=list(rows[0]))
        w.writeheader()
        w.writerows(rows)
    print(f'{len(cases)} cases, one shared profile {hashes.pop()}')


if __name__ == '__main__':
    main()
