#!/usr/bin/env python3
"""Run Jakiro boundary and packet regressions against a built ns-3.40 tree."""
import argparse
import copy
import csv
import json
import math
import os
import shutil
import subprocess
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
SIM = ROOT / 'build/scratch/ns3.40-rdma-simulator'
AUDIT = ROOT / 'config/jakiro-audit'
SMOKE = ROOT / 'config/jakiro-sigcomm25'


def read(path):
    return json.loads(path.read_text(encoding='utf-8'))


def run(command, directory, log_name):
    log_path = directory / (log_name + '.log')
    with log_path.open('w') as log:
        result = subprocess.run(command, cwd=directory, stdin=subprocess.DEVNULL,
                                stdout=log, stderr=subprocess.STDOUT)
    if result.returncode:
        raise RuntimeError('{} exited {}. See {}'.format(command[0], result.returncode, log_path))


def simulate(directory, name, config, *, trace=False, inject=None):
    config = copy.deepcopy(config)
    output = directory / (name + '.json')
    config['outputFile']['resultFile'] = str(output)
    config_path = directory / (name + '.cfg.json')
    config_path.write_text(json.dumps(config), encoding='utf-8')
    args = [str(SIM), str(config_path)]
    if trace:
        args += ['--enable-micro-trace=' + str(directory / (name + '.csv')),
                 '--micro-trace-max-lines=30000']
    if inject:
        args.append('--inject-single-drop=' + inject)
    run(args, directory, name)
    return read(output)


def trace_rows(directory, name):
    with (directory / (name + '.csv')).open(newline='') as stream:
        return list(csv.DictReader(stream))


def edges(directory):
    lib = str(ROOT / 'build/lib')
    exe = directory / 'jakiro-boundary-tests'
    libs = ['mtp', 'json-util', 'dcb', 'internet', 'network', 'core']
    compile_cmd = [os.environ.get('CXX', 'c++'), '-std=c++17', '-O2',
                   '-I' + str(ROOT / 'build/include'), str(ROOT / 'scripts/jakiro-boundary-tests.cc'),
                   '-L' + lib, '-Wl,-rpath,' + lib, '-Wl,-rpath-link,' + lib, '-Wl,--no-as-needed']
    run(compile_cmd + ['-lns3.40-' + name for name in libs] + ['-o', str(exe)], directory, 'build-edges')
    run([str(exe)], directory, 'edges')
    print((directory / 'edges.log').read_text(), end='')


def blocked(directory):
    name = 'blocked'
    result = simulate(directory, name, read(AUDIT / 'test1b_sg_drop.json'), trace=True)
    overall = result['overallStatistics']
    traces = trace_rows(directory, name)
    assert len(traces) == 8 and all(r['action'] == 'DROP_SG' for r in traces), traces
    assert overall['completedFlowCount'] == 0 and overall['censoredFlowCount'] == 2, overall
    assert overall['p99FctNs'] == overall['acknowledgedPayloadBytes'] == overall['totalThroughputBitps'] == 0
    assert all(not f['completed'] and f['fctNs'] == 0 for f in result['flowStatistics'])


def delivery(directory):
    cases = [('test3c_severe_incast_stress', None), ('test5b_tcp_drop', 'tcp_data:1:2')]
    for name, inject in cases:
        result = simulate(directory, name, read(AUDIT / (name + '.json')), inject=inject)
        stats = result['overallStatistics']
        flows = result['flowStatistics']
        first = stats['firstSentPayloadBytes']
        acked = stats['acknowledgedPayloadBytes']
        retx = stats['retransmittedPayloadBytes']
        assert 0 < acked <= first <= stats['offeredPayloadBytes'], stats
        assert math.isclose(retx / first, stats['totalRetxRateByte'], rel_tol=5e-6), stats
        assert sum(f['acknowledgedPayloadBytes'] for f in flows) == acked
        assert sum(f['retxCount'] for f in flows) == stats['retransmittedPayloadPackets']
        assert stats['completedFlowCount'] + stats['censoredFlowCount'] == stats['flowCount']
        if inject:
            assert retx > 0 and stats['completedFlowCount'] == 1, stats
        else:
            assert acked < stats['offeredPayloadBytes'] and stats['completedFlowCount'] == 0, stats


def switch_mark(directory):
    cfg = read(AUDIT / 'test2b_tcp_ecn.json')
    cfg['jakiroConfig']['preserveSwitchEcnConfig'] = True
    for row in cfg['topologyConfig']['flowControlConfig']:
        if row['nodes'] == 'switch':
            row['innerQueueDiscConfig'].update(EcnKMin='0B', EcnKMax='0B')
    simulate(directory, 'switch-mark', cfg, trace=True)
    rows = trace_rows(directory, 'switch-mark')
    marked = [r for r in rows if r['action'] == 'MARK_OUTER_CE']
    assert marked and all(r['outer_ecn'] == '3' for r in marked), marked
    assert any(r['action'] == 'ECN_THRESHOLD_NO_CHANGE' and r['outer_ecn'] == '0' for r in rows)


def tail(directory):
    cfg = read(AUDIT / 'test1a_vxlan_sequential.json')
    cfg['runtimeConfig']['stopTime'] = '0.100040s'
    cfg['jakiroConfig']['sampleInterval'] = '2ms'
    vnics = simulate(directory, 'tail', cfg)['jakiroStatistics']['vnics']
    assert any(v['roceTxBytes'] for v in vnics)
    for vnic in vnics:
        samples = vnic['throughputSeries']
        assert (samples[-1]['timeNs'], samples[-1]['windowNs']) == (100040000, 40000)
        for kind in ['roceTx', 'roceRx', 'tcpTx', 'tcpRx']:
            total = sum(s[kind + 'Bps'] * s['windowNs'] / 8e9 for s in samples)
            assert abs(total - vnic[kind + 'Bytes']) < 0.1, (vnic['name'], kind, total)


def queue_counts(value):
    if isinstance(value, dict):
        if 'queueLengthSampleCount' in value:
            yield value['queueLengthSampleCount']
        for child in value.values():
            yield from queue_counts(child)
    elif isinstance(value, list):
        for child in value:
            yield from queue_counts(child)


def queue_window(directory):
    result = simulate(directory, 'queue-window', read(AUDIT / 'test1b_sg_drop.json'))
    counts = list(queue_counts(result['switchStatistics']))
    assert counts and set(counts) == {500}, counts


def baseline(directory):
    for rate in ['200Gbps', '400Gbps']:
        cfg = read(SMOKE / 'smoke-m1-baseline-off.json')
        cfg['topologyConfig']['linkConfig'][0]['rate'] = rate
        cfg['jakiroConfig']['preserveSwitchEcnConfig'] = True
        for row in cfg['topologyConfig']['flowControlConfig']:
            if row['nodes'] == 'switch':
                row['innerQueueDiscConfig'].update(EcnKMin='0B', EcnKMax='0B')
        base = simulate(directory, 'baseline-' + rate, cfg)
        cfg['jakiroConfig']['enabled'] = True
        off = simulate(directory, 'all-off-' + rate, cfg)
        for key in ['overallStatistics', 'flowStatistics', 'switchStatistics']:
            assert base[key] == off[key], (rate, key)


def ablations(directory):
    for module in ['enableM1Vxlan', 'enableM2Dhtb', 'enableM3Rcft', 'enableM4SgNft']:
        cfg = read(AUDIT / 'test1a_vxlan_sequential.json')
        jk = cfg['jakiroConfig']
        jk[module] = jk['enableQpcCacheModel'] = False
        jk['events'] = [{'time': '0.101s', 'type': 'addSgRule',
                         'rule': {'ruleId': 391, 'priority': 1, 'proto': 'TCP', 'allow': True}}]
        data = simulate(directory, module, cfg)
        assert data['overallStatistics']['completedFlowCount'] == 2, module
        stats = data['jakiroStatistics']
        summary = stats['summary']
        if module == 'enableM1Vxlan':
            assert summary['vltActiveEntries'] == summary['vxlanEncapPkts'] == 0
        elif module == 'enableM2Dhtb':
            assert summary['qosPassPkts'] == summary['qosDropPkts'] == summary['qosEcnMarkPkts'] == 0
        elif module == 'enableM3Rcft':
            assert all(v['rcftCapacity'] == 0 for v in stats['vnics']) and not summary['rcftActiveEntries']
        else:
            assert all(h['sgRuleCount'] == 0 for h in stats['hosts']) and not summary['nftActiveEntries']


def injections(directory):
    models = [('test5a_roce_drop', 'roce_data:1:2', 'ROCEV2_RC_DATA'),
              ('test5b_tcp_drop', 'tcp_data:1:2', 'TCP_DATA'),
              ('test5c_cnp_drop', 'cnp:1:0', 'ROCEV2_CNP')]
    for scenario, inject, label in models:
        name = 'inject-' + scenario
        simulate(directory, name, read(AUDIT / (scenario + '.json')), trace=True, inject=inject)
        drops = [r for r in trace_rows(directory, name) if r['hook_stage'] == 'LINK_DROP_INJECT']
        assert len(drops) == 1 and drops[0]['proto'] == label, (name, drops)


def quota_sweep(directory):
    """Fig. 5 mechanism check with a known per-QP cap and the same observation window."""
    rows = []
    for quota in [10, 50, 100]:
        for offered in [quota // 2, quota, quota + 5]:
            cfg = read(AUDIT / 'test4_rcft_quota4_aging.json')
            cfg['runtimeConfig']['stopTime'] = '0.102s'
            jk = cfg['jakiroConfig']
            jk['rcftAgingTimeout'] = '100ms'
            for vnic in jk['vnics']:
                vnic['rcQpQuota'] = quota
            sender, sink = cfg['applicationConfig'][0], cfg['applicationConfig'][-1]
            cfg['applicationConfig'] = [sender, sink]
            sender['applicationConfig'].update(ConcurrentFlows=offered, IncastFlowInterval='0ns',
                                                TrafficSizeBytes=2000000)
            sender['socketConfig']['RateCap'] = '1Gbps'
            name = 'quota-{}-{}'.format(quota, offered)
            data = simulate(directory, name, cfg)
            stats = data['overallStatistics']
            host = next(h for h in data['jakiroStatistics']['hosts'] if h['hostNode'] == 0)
            admitted = host['rcftActiveEntries']
            assert admitted == min(offered, quota), (quota, offered, admitted)
            rows.append([quota, offered, admitted, stats['totalThroughputBitps'] / 1e9])
    with (directory / 'quota-sweep.csv').open('w', newline='') as output:
        writer = csv.writer(output)
        writer.writerow(['quota', 'offeredQps', 'admittedQps', 'goodputGbps'])
        writer.writerows(rows)


def paper_windows(directory):
    """Time-weighted wire rates over fixed, pre-declared simulation windows."""
    rates = []
    def collect(figure, case, vnic, fields, windows):
        data = read(directory / 'output/jakiro-sigcomm25' / (case + '.json'))
        samples = next(v['throughputSeries'] for v in data['jakiroStatistics']['vnics']
                       if v['name'] == vnic)
        for left_ms, right_ms in windows:
            left, right = left_ms * 1000000, right_ms * 1000000
            integral = covered = 0
            for sample in samples:
                end = sample['timeNs']
                start = end - sample['windowNs']
                overlap = max(0, min(end, right) - max(start, left))
                integral += sum(sample[field] for field in fields) * overlap
                covered += overlap
            assert covered == right - left, (case, vnic, left_ms, right_ms, covered)
            rates.append([figure, case, vnic, '+'.join(fields), left_ms, right_ms,
                          integral / covered / 1e9])

    intervals = [(100, 115), (115, 130), (130, 145)]
    for case in ['smoke-m2-dhtb', 'smoke-m2-stb']:
        for field in ['roceRxBps', 'tcpRxBps']:
            collect('4c', case, 'VM3', [field], intervals + [(b - 5, b) for _, b in intervals])
    for vnic in ['VM3-1', 'VM3-2', 'VM3-3']:
        collect('4d', 'smoke-m2-inter-jakiro', vnic, ['roceRxBps', 'tcpRxBps'], intervals)
    for suffix in ['with-rcft', 'without-rcft']:
        collect('14c', 'smoke-m3-noisy-' + suffix, 'VM1-2-Innocent', ['roceTxBps'], [(100, 125), (115, 125)])
    for suffix in ['proactive', 'full-upcall']:
        collect('8b', 'smoke-m4-' + suffix, 'VM1', ['roceTxBps'], [(100, 112), (112, 117), (112, 145), (135, 145)])
    with (directory / 'paper-windows.csv').open('w', newline='') as output:
        writer = csv.writer(output)
        writer.writerow(['figure', 'scenario', 'vnic', 'series', 'fromMs', 'toMs', 'gbps'])
        writer.writerows(rates)


def full(directory):
    """Run the official experiment driver and every unchanged audit fixture in isolation."""
    run_dir = directory / 'full'
    configs = run_dir / 'config'
    configs.mkdir(parents=True)
    for path in (ROOT / 'config').iterdir():
        if path == SMOKE:
            shutil.copytree(path, configs / path.name)
        else:
            (configs / path.name).symlink_to(path, target_is_directory=path.is_dir())
    (run_dir / 'build').symlink_to(ROOT / 'build', target_is_directory=True)
    (run_dir / 'scripts').mkdir()
    shutil.copy2(ROOT / 'scripts/plot_jakiro.py', run_dir / 'scripts')
    os.environ.setdefault('MPLBACKEND', 'Agg')
    source_configs = sorted(SMOKE.glob('*.json')) + sorted(AUDIT.glob('*.json'))
    for config_path in source_configs:
        result = run_dir / read(config_path)['outputFile']['resultFile']
        result.parent.mkdir(parents=True, exist_ok=True)
    run(['bash', 'config/jakiro-sigcomm25/run_all.sh'], run_dir, 'official')
    for config_path in sorted(AUDIT.glob('*.json')):
        name = config_path.stem
        run([str(SIM), str(config_path), '--enable-micro-trace=' + str(run_dir / (name + '.csv')),
             '--micro-trace-max-lines=3000'], run_dir, name)
    summary = {}
    for config_path in source_configs:
        result_path = run_dir / read(config_path)['outputFile']['resultFile']
        data = read(result_path)
        stats = data['overallStatistics']
        assert stats['completedFlowCount'] + stats['censoredFlowCount'] == stats['flowCount'], config_path
        assert stats['acknowledgedPayloadBytes'] <= stats['firstSentPayloadBytes'] <= stats['offeredPayloadBytes']
        assert sum(f.get('acknowledgedPayloadBytes', 0) for f in data['flowStatistics']) == stats['acknowledgedPayloadBytes']
        summary[config_path.stem] = stats
        print('PASS', config_path.stem, flush=True)
    plots = list((run_dir / 'output/jakiro-sigcomm25/plots').glob('*.png'))
    assert len(summary) == 24 and len(plots) == 4, (len(summary), len(plots))
    paper_windows(run_dir)
    (run_dir / 'summary.json').write_text(json.dumps(summary, indent=2), encoding='utf-8')


def main():
    checks = {'edges': edges, 'blocked': blocked, 'delivery': delivery, 'switch-mark': switch_mark,
              'tail': tail, 'queue-window': queue_window, 'baseline': baseline, 'ablations': ablations,
              'injections': injections, 'quota-sweep': quota_sweep, 'full': full}
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--case', choices=checks, action='append', help='repeat for a subset')
    parser.add_argument('--output-parent', type=Path, help='parent for a new, isolated run directory')
    args = parser.parse_args()
    if not __debug__:
        parser.error('Run without -O to enable the regression assertions')
    directory = Path(tempfile.mkdtemp(prefix='jakiro-regressions-', dir=args.output_parent)).resolve()
    print('Results:', directory, flush=True)
    (directory / 'config').symlink_to(ROOT / 'config', target_is_directory=True)
    for name in args.case or [name for name in checks if name != 'full']:
        checks[name](directory)
        print('PASS', name, flush=True)


if __name__ == '__main__':
    main()
