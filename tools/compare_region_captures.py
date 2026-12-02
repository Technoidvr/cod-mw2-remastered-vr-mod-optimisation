"""OptiLord-Lab: compare two analyzed region captures (A = baseline, B = candidate).

Usage:
    python -I tools/analyze_region_capture.py captureA.bin --output outA
    python -I tools/analyze_region_capture.py captureB.bin --output outB
    python -I tools/compare_region_captures.py outA outB [--marker slow]

Reads each folder's pairs.csv (one row per owner eye) and prints per-eye
owner time and DrawIndexed statistics, plus the B-A delta. A slow spot where
draws rise points at geometry/culling; a slow spot where draws stay flat but
us_per_draw rises points at a stall (driver, shader compile, streaming, lock).
CPU wall time only, owner thread only. No third-party dependencies.
"""
import argparse
import csv
from pathlib import Path

EYES = {0: 'left', 1: 'right', 2: 'scope'}
METRICS = ('owner_ms', 'draw_indexed', 'us_per_draw')


def percentile(values, fraction):
    if not values:
        return float('nan')
    ordered = sorted(values)
    return ordered[min(len(ordered) - 1, int(len(ordered) * fraction))]


def load(folder, marker):
    path = Path(folder) / 'pairs.csv'
    if not path.exists():
        raise SystemExit(f'{path} missing: run analyze_region_capture.py on the capture first')
    data = {}
    with path.open(newline='', encoding='utf-8') as source:
        for row in csv.DictReader(source):
            if marker and row['marker'] != marker:
                continue
            eye = int(row['eye'])
            for metric in METRICS:
                if row[metric]:
                    data.setdefault((eye, metric), []).append(float(row[metric]))
    return data


def summary(values):
    return (len(values), sum(values) / len(values) if values else float('nan'),
            percentile(values, .5), percentile(values, .95), percentile(values, .99),
            max(values) if values else float('nan'))


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('baseline', type=Path)
    parser.add_argument('candidate', type=Path)
    parser.add_argument('--marker', default='', help='only rows after this capture marker (normal/slow/visual)')
    args = parser.parse_args()
    a, b = load(args.baseline, args.marker), load(args.candidate, args.marker)
    print(f'{"eye":6} {"metric":13} {"":3} {"n":>6} {"mean":>9} {"p50":>9} {"p95":>9} {"p99":>9} {"max":>9}')
    for eye in sorted({key[0] for key in a} | {key[0] for key in b}):
        for metric in METRICS:
            rows = []
            for label, data in (('A', a), ('B', b)):
                stats = summary(data.get((eye, metric), []))
                rows.append(stats)
                print(f'{EYES.get(eye, eye):6} {metric:13} {label:3} {stats[0]:6d} ' +
                      ' '.join(f'{value:9.3f}' for value in stats[1:]))
            delta = [rb - ra for ra, rb in zip(rows[0][1:], rows[1][1:])]
            print(f'{"":6} {"":13} {"B-A":3} {"":6} ' + ' '.join(f'{value:+9.3f}' for value in delta))


if __name__ == '__main__':
    main()
