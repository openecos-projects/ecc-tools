#!/usr/bin/env python3
"""Build a unified single-file IRCX_CAP_TABLE_V2 pattern capacitance library from an ITF process file.

Pipeline (all field solves use the native sfs::fdm::FDM2DSolver binaries in this directory):
  1. ircx_process_dump             -> export process stack, scaling, and etch tables
  2. ircx_pattern_grid_solver      -> dense nominal-width fallback grid (SECTION GRID)
  3. ircx_pattern_base_solver      -> sampled base cross-section table (main IRCX_CAP_TABLE_V2 body)
  4. ircx_pattern_finite_solver    -> adjacent-layer finite-conductor correction table (SECTION FINITE)
  5. ircx_xlayer_retention_solver  -> cross-layer lateral coupling (SECTION XLAYER, optional if --map)
                                      and dielectric retention model (SECTION RETENTION)
  6. ircx_pack_captab              -> pack all sections into a single IRCX_CAP_TABLE_V2 .captab file
"""

import argparse
from collections import Counter
from dataclasses import dataclass
import hashlib
import json
import math
import os
from pathlib import Path
import random
import shutil
import subprocess
import sys
import tempfile
import time


DEFAULT_BASE_SEED = 2026102601
DEFAULT_FINITE_SEED = 2026103001

REQUIRED_TOOLS = (
    'ircx_process_dump',
    'ircx_pattern_grid_solver',
    'ircx_pattern_base_solver',
    'ircx_pattern_finite_solver',
    'ircx_xlayer_retention_solver',
    'ircx_pack_captab',
)


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open('rb') as f:
        for chunk in iter(lambda: f.read(1 << 20), b''):
            h.update(chunk)
    return h.hexdigest()


def parse_widths(path: Path) -> dict[str, float]:
    out: dict[str, float] = {}
    for line in path.read_text().splitlines():
        s = line.strip()
        if not s or s.startswith('#'):
            continue
        parts = s.split()
        if len(parts) < 2:
            raise ValueError(f'invalid width entry in {path}: {line!r}')
        out[parts[0]] = float(parts[1])
    return out


def resolve_tools(bin_dir: Path | None) -> dict[str, Path]:
    script_dir = Path(__file__).resolve().parent
    repo_root = script_dir.parents[4]
    candidates: list[Path] = []
    if bin_dir is not None:
        candidates.append(bin_dir.resolve())
    else:
        candidates.extend([
            repo_root / 'bin',
            repo_root / 'build' / 'bin',
            repo_root / 'build' / 'src' / 'operation' / 'iRCX' / 'tools' / 'pattern_lib_builder',
            Path.cwd() / 'bin',
            Path.cwd() / 'build' / 'bin',
            Path.cwd() / 'build' / 'src' / 'operation' / 'iRCX' / 'tools' / 'pattern_lib_builder',
        ])

    resolved: dict[str, Path] = {}
    missing: list[str] = []
    for name in REQUIRED_TOOLS:
        found: Path | None = None
        for d in candidates:
            p = d / name
            if p.is_file() and os.access(p, os.X_OK):
                found = p
                break
        if found is None and bin_dir is None:
            w = shutil.which(name)
            if w is not None:
                found = Path(w)
        if found is None:
            missing.append(name)
        else:
            resolved[name] = found

    if missing:
        searched = ', '.join(str(c) for c in candidates)
        raise FileNotFoundError(
            f'Missing pattern library builder binaries: {", ".join(missing)}\n'
            f'Searched: {searched}\n'
            f'Build them first with: cmake --build build --target ircx_pattern_lib_tools'
        )
    return resolved


def build_process_json(
    tools: dict[str, Path],
    itf_path: Path,
    widths_path: Path | None,
    window: float,
    use_etch: bool,
    work_dir: Path,
    env: dict[str, str],
) -> tuple[dict, Path]:
    dump_path = work_dir / 'process.dump'
    subprocess.run(
        [str(tools['ircx_process_dump']), str(itf_path), str(dump_path)],
        env=env,
        check=True,
    )

    raw_widths = parse_widths(widths_path) if widths_path is not None else None
    hns = 1.0
    layers: list[dict] = []
    scalar_etch: dict[str, float] = {}
    vws_etch: dict[str, list[dict]] = {}

    for line in dump_path.read_text().splitlines():
        f = line.split()
        if not f or f[0] == 'IRCX_PROCESS_V1':
            continue
        if f[0] == 'H':
            hns = float(f[1])
        elif f[0] == 'L':
            name = f[1]
            wmin, smin, btm, top = map(float, f[2:6])
            if raw_widths is not None and name in raw_widths:
                # Apply HALF_NODE_SCALE_FACTOR to drawn nominal widths.
                phys_width = round(raw_widths[name] * hns, 12)
            else:
                if raw_widths is not None:
                    print(
                        f'[warn] layer {name} not found in {widths_path}; defaulting width to wmin={wmin}',
                        file=sys.stderr,
                    )
                phys_width = wmin
            layers.append({
                'name': name,
                'wmin': wmin,
                'smin': smin,
                'bottom': btm,
                'top': top,
                'width': phys_width,
                'etch': [],
            })
        elif f[0] == 'S':
            scalar_etch[f[1]] = float(f[2])
        elif f[0] == 'E':
            name = f[1]
            nw, ns = int(f[2]), int(f[3])
            idx = 4
            ws = list(map(float, f[idx:idx + nw]))
            idx += nw
            gs = list(map(float, f[idx:idx + ns]))
            idx += ns
            vals = list(map(float, f[idx:idx + nw * ns]))
            mat = [vals[r * ns:(r + 1) * ns] for r in range(nw)]
            vws_etch.setdefault(name, []).append({'width': ws, 'gap': gs, 'values': mat})

    if not layers:
        raise ValueError(f'No routing layers found in process file {itf_path}')

    if use_etch:
        for layer in layers:
            name = layer['name']
            se = scalar_etch.get(name, 0.0)
            if abs(se) > 0.0:
                # 1x1 constant table so PatternCapacitanceTable & FinitePatternTable apply scalar etch identically.
                layer['etch'].append({'width': [0.0], 'gap': [0.0], 'values': [[se]]})
            for tbl in vws_etch.get(name, []):
                layer['etch'].append(tbl)

    scaled_widths_path = work_dir / 'widths_scaled.txt'
    scaled_widths_path.write_text(''.join(f"{l['name']} {l['width']:.12g}\n" for l in layers))

    process = {
        'window': window,
        'half_node_scale_factor': hns,
        'layers': layers,
        'itf': str(itf_path.resolve()),
        'itf_sha256': sha256_file(itf_path),
        'width_map': str(widths_path.resolve()) if widths_path is not None else '',
        'width_map_sha256': sha256_file(widths_path) if widths_path is not None else '',
        'etch': use_etch,
    }
    (work_dir / 'process.json').write_text(json.dumps(process, indent=2) + '\n')
    return process, scaled_widths_path


@dataclass(eq=True)
class Section:
    master: str
    lower: str
    upper: str
    width: float
    left: list
    right: list


def make_key(s: Section) -> str:
    scale = 1000000
    fields = [
        s.master,
        s.lower,
        s.upper,
        str(scale),
        f'{s.width * scale:.12g}',
        str(len(s.left)),
        str(len(s.right)),
    ]
    fields += [f'{x * scale:.12g}' for a, b in s.left + s.right for x in (a, b)]
    return ' '.join(fields)


def layer_scalar_etch(layer: dict) -> float:
    tot = 0.0
    for e in layer.get('etch', []):
        if len(e['width']) == 1 and len(e['gap']) == 1:
            tot += float(e['values'][0][0])
    return tot


def safe_width_bounds(layer: dict) -> tuple[float, float]:
    se = layer_scalar_etch(layer)
    # Satisfy inDomain (>= 0.5*min(wmin, width)) and stay positive after positive etch.
    wlo = max(0.5 * min(layer['wmin'], layer['width']), 2.0 * max(0.0, se) + 0.05 * layer['wmin'])
    whi = max(8.0, 4.0 * layer['width'])
    return wlo, whi


def safe_gap_lo(layer: dict) -> float:
    se = layer_scalar_etch(layer)
    # Satisfy inDomain (>= 0.25*smin) and avoid shorting under negative etch.
    return max(0.25 * layer['smin'], -2.0 * min(0.0, se) + 0.05 * layer['smin'])


def sample_sections_rank(process: dict, seed: int, count: int, max_rank: int = 1) -> list[str]:
    rng = random.Random(seed)
    names = [l['name'] for l in process['layers']]
    window = process['window']
    result: set[str] = set()

    def logdraw(a: float, b: float) -> float:
        return math.exp(rng.uniform(math.log(a), math.log(b)))

    for m, layer in enumerate(process['layers']):
        wlo, whi = safe_width_bounds(layer)
        glo = safe_gap_lo(layer)
        if glo >= window:
            raise ValueError(f'minimum spacing {glo} exceeds window {window} for layer {layer["name"]}')
        for lower in ['SUBSTRATE'] + names[:m]:
            for upper in ['-'] + names[m + 1:]:
                for nl in range(max_rank + 1):
                    for nr in range(max_rank + 1):
                        for sample in range(count):
                            nominal = (sample % 2 == 0)

                            def draw_width() -> float:
                                if nominal or rng.random() < 0.2:
                                    return layer['width']
                                return logdraw(wlo, whi)

                            width = draw_width()
                            sides = []
                            for side, n in enumerate((nl, nr)):
                                for _ in range(10000):
                                    wires = []
                                    offset = 0.0
                                    for _j in range(n):
                                        gap = logdraw(glo, window)
                                        w = draw_width()
                                        offset += gap
                                        if offset > window:
                                            break
                                        near = width / 2.0 + offset
                                        wires.append((-near - w, -near) if side == 0 else (near, near + w))
                                        offset += w
                                    if len(wires) == n:
                                        sides.append(wires)
                                        break
                                else:
                                    raise ValueError(f'sampling domain failed for layer {layer["name"]}')
                            s = Section(names[m], lower, upper, width, *sides)
                            result.add(make_key(s))
    return sorted(result)


def sample_finite_rank(process: dict, seed: int, count: int, max_rank: int = 1) -> list[str]:
    rng = random.Random(seed + 17)
    layers = process['layers']
    names = [l['name'] for l in layers]
    result: set[str] = set()
    for key in sample_sections_rank(process, seed, count, max_rank=max_rank):
        f = key.split()
        m = names.index(f[0])
        lo = names.index(f[1]) if f[1] != 'SUBSTRATE' else -1
        hi = names.index(f[2]) if f[2] != '-' else len(names)
        master_width = float(f[4]) / float(f[3])
        for n in (m - 1, m + 1):
            if not (lo < n < hi and 0 <= n < len(names)):
                continue
            layer = layers[n]
            wlo, whi = safe_width_bounds(layer)
            width = layer['width'] if rng.random() < 0.65 else math.exp(rng.uniform(math.log(wlo), math.log(whi)))
            touching = (master_width + width) / 2.0
            height = max(layers[n]['bottom'] - layers[m]['top'], layers[m]['bottom'] - layers[n]['top'])
            choice = rng.random()
            if choice < 0.15:
                offset = 0.0
            elif choice < 0.50:
                offset = rng.uniform(-touching, touching)
            else:
                gap = math.expm1(rng.uniform(0.0, math.log1p(process['window'] / height))) * height
                offset = (touching + gap) * rng.choice((-1, 1))
            a, b = (offset - width / 2.0) * 1e6, (offset + width / 2.0) * 1e6
            result.add(f'{key} | {names[n]} 1000000 {a:.12g} {b:.12g}')
    return sorted(result)


def table_header(process: dict, finite: bool) -> str:
    lines = [
        'IRCX_FINITE_TABLE_V2' if finite else 'IRCX_CAP_TABLE_V2',
        f'{process["window"]} {len(process["layers"])}',
    ]

    def nums(values) -> str:
        return ' '.join(format(float(v), '.17g') for v in values)

    for layer in process['layers']:
        lines.append(
            layer['name'] + ' '
            + nums(layer[k] for k in ['width', 'wmin', 'smin', 'bottom', 'top']) + ' '
            + str(len(layer['etch']))
        )
        for etch in layer['etch']:
            lines.extend([
                f'{len(etch["width"])} {len(etch["gap"])}',
                nums(etch['width']),
                nums(etch['gap']),
                nums(x for row in etch['values'] for x in row),
            ])
    return '\n'.join(lines) + '\n'


def read_rows(path: Path, keys: list[str]):
    with path.open() as f:
        for key in keys:
            line = f.readline()
            if not line or '\t' not in line:
                raise ValueError(f'missing field row in {path}')
            found, data = line.rstrip('\n').split('\t')
            if found != key:
                raise ValueError(f'key mismatch in {path}')
            yield data


def check_raw(key: str, raw: list[float], values: list[float], parallel: bool) -> float:
    f = key.split()
    n = int(f[5]) + int(f[6])
    lower = f[1] != 'SUBSTRATE'
    upper = f[2] != '-'
    if len(raw) != 1 + n + int(parallel) + int(lower) + int(upper):
        raise ValueError('incomplete Maxwell row')
    if not all(math.isfinite(v) for v in raw) or raw[0] <= 0:
        raise ValueError('invalid Maxwell row')
    if len(values) != 3 + n + int(parallel):
        raise ValueError('missing separate field components')
    if (not lower and values[n + 1] != 0) or (not upper and values[n + 2] != 0):
        raise ValueError('nonzero absent crossing')
    balance = (sum(values) - raw[0]) / raw[0]
    if abs(balance) > 0.010000000001:
        raise ValueError(f'field component imbalance exceeds 1%: {balance}')
    return balance


def rejection_reasons(base: list[float], absolute: list[float], correction: list[float],
                      tolerance: float = 0.01) -> list[str]:
    if not correction or not base or not absolute:
        return ['solver_failure']
    if len(absolute) != len(base) + 1 or len(correction) != len(absolute):
        raise ValueError('field output dimensions differ')
    if not all(math.isfinite(v) and v >= 0 for v in base + absolute + correction):
        return ['invalid_coefficient']
    total = sum(base)
    if total <= 0:
        return ['invalid_baseline_total']
    actual = [b * r for b, r in zip(base, correction)] + [correction[-1]]
    reasons = []
    if sum(absolute) < (1.0 - tolerance) * total:
        reasons.append('raw_total_decrease')
    if sum(actual) < (1.0 - tolerance) * total:
        reasons.append('stored_total_decrease')
    if sum(abs(a - c) for a, c in zip(absolute, actual)) > tolerance * total:
        reasons.append('large_clipping_change')
    return reasons


def pack_table(
    process: dict,
    keys: list[str],
    source: Path,
    output: Path,
    finite: bool,
    max_rejected_fraction: float = 0.005,
) -> dict:
    valid: list[str] = []
    rejected: list[dict] = []
    max_balance = 0.0
    clipped_reference = 0

    def family(key: str):
        f = key.split()
        n = int(f[5]) + int(f[6])
        return tuple(f[:3] + f[5:7] + ([f[8 + 2 * n]] if finite else []))

    planned_families = Counter(family(k) for k in keys)
    accepted_families: Counter = Counter()

    rows = read_rows(source, keys)
    raw_base = read_rows(Path(str(source) + ('.base.raw' if finite else '.raw')), keys)
    if finite:
        bases = read_rows(Path(str(source) + '.base'), keys)
        absolute = read_rows(Path(str(source) + '.absolute'), keys)
        raw_finite = read_rows(Path(str(source) + '.absolute.raw'), keys)

    for key, data in zip(keys, rows):
        f = key.split()
        n = int(f[5]) + int(f[6])
        raw = list(map(float, next(raw_base).split()))
        if finite:
            base = list(map(float, next(bases).split()))
            updated = list(map(float, next(absolute).split()))
            raw_v = list(map(float, next(raw_finite).split()))
        if data.strip() == 'F':
            rejected.append({'key': key, 'reasons': ['solver_failure']})
            continue
        values = list(map(float, data.split()))
        if len(values) != n + (4 if finite else 3):
            raise ValueError('missing separate coefficients')
        if not all(math.isfinite(v) and v >= 0 for v in values):
            raise ValueError('invalid stored component')
        if finite:
            if any(v > 1.0 for v in values[:-1]):
                raise ValueError('correction ratio exceeds 1')
            balance = check_raw(key, raw, base, False)
            balance_v = check_raw(key, raw_v, updated, True)
            reasons = rejection_reasons(base, updated, values)
            if reasons:
                rejected.append({'key': key, 'reasons': reasons})
                continue
            max_balance = max(max_balance, abs(balance), abs(balance_v))
        else:
            balance = check_raw(key, raw, values, False)
            max_balance = max(max_balance, abs(balance))
        clipped_reference += int(sum(raw) < 0)
        valid.append(key + '\t' + data + '\n')
        accepted_families[family(key)] += 1

    incomplete = {
        str(k): {'planned': v, 'accepted': accepted_families[k], 'minimum': min(64, v)}
        for k, v in planned_families.items()
        if accepted_families[k] < min(64, v)
    }
    report = {
        'planned': len(keys),
        'accepted': len(valid),
        'rejected': len(rejected),
        'max_charge_balance_relative': max_balance,
        'clipped_reference_rows': clipped_reference,
        'field_tolerance': 0.01,
        'max_rejected_fraction': max_rejected_fraction,
        'families': len(planned_families),
        'minimum_accepted_family': min((accepted_families[k] for k in planned_families), default=0),
        'incomplete_families': incomplete,
        'rejections': rejected[:20],
    }
    output.with_suffix('.quality.json').write_text(json.dumps(report, indent=2) + '\n')
    if not valid or len(rejected) > len(keys) * max_rejected_fraction or incomplete:
        raise ValueError(
            f'quality check failed for {output}: rejected={len(rejected)}/{len(keys)} '
            f'incomplete={len(incomplete)}'
        )
    with output.open('w') as out:
        out.write(table_header(process, finite))
        out.write(str(len(valid)) + '\n')
        out.writelines(valid)
        out.write('END\n')
    return report


def build_captab_v2(args: argparse.Namespace) -> dict:
    t0 = time.monotonic()
    itf_path = Path(args.itf).resolve()
    out_path = Path(args.out).resolve()
    map_path = Path(args.map).resolve() if args.map else None
    widths_path = Path(args.widths).resolve() if args.widths else None
    bin_dir = Path(args.bin_dir).resolve() if args.bin_dir else None

    if not itf_path.is_file():
        raise FileNotFoundError(f'ITF file not found: {itf_path}')
    if map_path is not None and not map_path.is_file():
        raise FileNotFoundError(f'Layer map file not found: {map_path}')
    if widths_path is not None and not widths_path.is_file():
        raise FileNotFoundError(f'Widths file not found: {widths_path}')
    if args.samples_per_family < 1:
        raise ValueError('--samples-per-family must be >= 1')
    if not (0 <= args.max_rank <= 3):
        raise ValueError('--max-rank must be in [0, 3]')
    if args.threads < 1:
        raise ValueError('--threads must be >= 1')
    if args.window <= 0.0:
        raise ValueError('--window must be > 0')

    tools = resolve_tools(bin_dir)
    env = {**os.environ, 'OMP_DYNAMIC': 'FALSE', 'OMP_WAIT_POLICY': 'PASSIVE'}
    etch_flag = '1' if args.etch else '0'

    tmp_ctx = None
    if args.work_dir:
        work_dir = Path(args.work_dir).resolve()
        work_dir.mkdir(parents=True, exist_ok=True)
    else:
        tmp_ctx = tempfile.TemporaryDirectory(prefix='ircx_captab_v2_')
        work_dir = Path(tmp_ctx.name)

    try:
        # 1. Export process metadata and physical scaled widths
        process, scaled_widths = build_process_json(
            tools, itf_path, widths_path, args.window, args.etch, work_dir, env
        )
        print(
            f'[1/6] process loaded: {len(process["layers"])} routing layers, '
            f'half_node_scale={process["half_node_scale_factor"]}, window={args.window} um, etch={args.etch}',
            flush=True,
        )

        # 2. Fallback grid (SECTION GRID)
        t_g = time.monotonic()
        grid_dir = work_dir / 'grid'
        grid_dir.mkdir(exist_ok=True)
        grid_out = grid_dir / 'fallback.captab'
        r_grid = subprocess.run(
            [
                str(tools['ircx_pattern_grid_solver']),
                str(itf_path),
                str(scaled_widths),
                str(grid_out),
                etch_flag,
                str(args.threads),
            ],
            env=env,
            capture_output=True,
            text=True,
            check=True,
        )
        dt_grid = time.monotonic() - t_g
        print(f'[2/6] grid done in {dt_grid:.1f}s | {r_grid.stdout.strip()}', flush=True)

        # 3. Base cross-section pattern table (main body)
        t_b = time.monotonic()
        base_dir = work_dir / 'base'
        base_dir.mkdir(exist_ok=True)
        base_keys = sample_sections_rank(process, args.base_seed, args.samples_per_family, max_rank=args.max_rank)
        base_req = base_dir / 'samples.req'
        base_tbl = base_dir / 'samples.table'
        base_req.write_text('\n'.join(base_keys) + '\n')
        r_base = subprocess.run(
            [
                str(tools['ircx_pattern_base_solver']),
                str(itf_path),
                str(base_req),
                str(base_tbl),
                etch_flag,
                str(args.threads),
            ],
            env=env,
            capture_output=True,
            text=True,
        )
        if r_base.returncode not in (0, 2):
            raise RuntimeError(
                f'ircx_pattern_base_solver failed (exit {r_base.returncode}):\n{r_base.stdout}\n{r_base.stderr}'
            )
        base_out = base_dir / 'patterns.captab'
        base_rep = pack_table(
            process, base_keys, base_tbl, base_out, finite=False, max_rejected_fraction=args.max_rejected_fraction
        )
        for suf in ('', '.raw', '.fallbacks'):
            Path(str(base_tbl) + suf).unlink(missing_ok=True)
        base_req.unlink(missing_ok=True)
        base_rep.update({
            'samples_per_family': args.samples_per_family,
            'max_rank': args.max_rank,
            'seed': args.base_seed,
            'format': 2,
        })
        (base_dir / 'preparation.json').write_text(json.dumps(base_rep, indent=2) + '\n')
        dt_base = time.monotonic() - t_b
        print(
            f'[3/6] base done in {dt_base:.1f}s | accepted={base_rep["accepted"]}/{base_rep["planned"]} '
            f'max_bal={base_rep["max_charge_balance_relative"]:.5f} '
            f'clipped={base_rep["clipped_reference_rows"]}',
            flush=True,
        )

        # 4. Finite adjacent-layer correction table (SECTION FINITE)
        t_f = time.monotonic()
        fin_dir = work_dir / 'finite'
        fin_dir.mkdir(exist_ok=True)
        fin_keys = sample_finite_rank(process, args.finite_seed, args.samples_per_family, max_rank=args.max_rank)
        fin_rep = {'planned': 0, 'accepted': 0, 'rejected': 0, 'max_charge_balance_relative': 0.0}
        if fin_keys:
            fin_req = fin_dir / 'samples.req'
            fin_tbl = fin_dir / 'samples.table'
            fin_req.write_text('\n'.join(fin_keys) + '\n')
            r_fin = subprocess.run(
                [
                    str(tools['ircx_pattern_finite_solver']),
                    str(itf_path),
                    str(fin_req),
                    str(fin_tbl),
                    etch_flag,
                    str(args.threads),
                ],
                env=env,
                capture_output=True,
                text=True,
            )
            if r_fin.returncode not in (0, 2):
                raise RuntimeError(
                    f'ircx_pattern_finite_solver failed (exit {r_fin.returncode}):\n{r_fin.stdout}\n{r_fin.stderr}'
                )
            fin_out = fin_dir / 'finite.captab'
            fin_rep = pack_table(
                process, fin_keys, fin_tbl, fin_out, finite=True, max_rejected_fraction=args.max_rejected_fraction
            )
            for suf in ('', '.base', '.absolute', '.base.raw', '.absolute.raw', '.fallbacks'):
                Path(str(fin_tbl) + suf).unlink(missing_ok=True)
            fin_req.unlink(missing_ok=True)
            fin_rep.update({
                'samples_per_family': args.samples_per_family,
                'max_rank': args.max_rank,
                'seed': args.finite_seed,
                'format': 2,
            })
            (fin_dir / 'preparation.json').write_text(json.dumps(fin_rep, indent=2) + '\n')
        dt_fin = time.monotonic() - t_f
        print(
            f'[4/6] finite done in {dt_fin:.1f}s | accepted={fin_rep["accepted"]}/{fin_rep["planned"]} '
            f'max_bal={fin_rep["max_charge_balance_relative"]:.5f}',
            flush=True,
        )

        # 5. Cross-layer lateral coupling (SECTION XLAYER) + retention (SECTION RETENTION)
        t_x = time.monotonic()
        xlayer_msg = 'skipped (no --map)'
        if len(process['layers']) >= 2:
            if map_path is not None:
                r_xl = subprocess.run(
                    [
                        str(tools['ircx_xlayer_retention_solver']),
                        'xlayer',
                        str(itf_path),
                        str(scaled_widths),
                        str(map_path),
                        str(work_dir / 'xlayer.captab'),
                        str(min(args.threads, 32)),
                    ],
                    env=env,
                    capture_output=True,
                    text=True,
                    check=True,
                )
                xlayer_msg = r_xl.stdout.strip()
            r_ret = subprocess.run(
                [
                    str(tools['ircx_xlayer_retention_solver']),
                    'retention',
                    str(itf_path),
                    str(scaled_widths),
                    str(work_dir / 'retention.json'),
                    str(min(args.threads, 8)),
                ],
                env=env,
                capture_output=True,
                text=True,
                check=True,
            )
            ret_msg = r_ret.stdout.strip()
        else:
            xlayer_msg = 'skipped (<2 routing layers)'
            ret_msg = 'skipped (<2 routing layers)'
        dt_x = time.monotonic() - t_x
        print(f'[5/6] xlayer/retention done in {dt_x:.1f}s | {xlayer_msg} | {ret_msg}', flush=True)

        # 6. Pack into single unified IRCX_CAP_TABLE_V2 .captab
        out_path.parent.mkdir(parents=True, exist_ok=True)
        r_pack = subprocess.run(
            [str(tools['ircx_pack_captab']), str(work_dir), str(out_path)],
            env=env,
            capture_output=True,
            text=True,
            check=True,
        )
        dt_tot = time.monotonic() - t0
        print(f'[6/6] {r_pack.stdout.strip()} (total {dt_tot:.1f}s)', flush=True)

        summary = {
            'output': str(out_path),
            'size_bytes': out_path.stat().st_size,
            'itf': str(itf_path),
            'map': str(map_path) if map_path else '',
            'widths': str(widths_path) if widths_path else '',
            'window': args.window,
            'half_node_scale_factor': process['half_node_scale_factor'],
            'etch': args.etch,
            'max_rank': args.max_rank,
            'samples_per_family': args.samples_per_family,
            'base_accepted': base_rep['accepted'],
            'base_rejected': base_rep['rejected'],
            'base_max_bal': base_rep['max_charge_balance_relative'],
            'finite_accepted': fin_rep['accepted'],
            'finite_rejected': fin_rep['rejected'],
            'finite_max_bal': fin_rep['max_charge_balance_relative'],
            'wall_s': round(dt_tot, 1),
            'grid_s': round(dt_grid, 1),
            'base_s': round(dt_base, 1),
            'finite_s': round(dt_fin, 1),
            'xlayer_ret_s': round(dt_x, 1),
        }
        if args.work_dir:
            (work_dir / 'summary.json').write_text(json.dumps(summary, indent=2) + '\n')
        return summary
    finally:
        if tmp_ctx is not None:
            tmp_ctx.cleanup()


def parse_args(argv: list[str] | None = None) -> argparse.Namespace:
    default_threads = min(os.cpu_count() or 4, 32)
    ap = argparse.ArgumentParser(
        description='Build a unified single-file IRCX_CAP_TABLE_V2 pattern capacitance table from an ITF file.'
    )
    ap.add_argument('--itf', required=True, help='Input ITF process technology file')
    ap.add_argument('--out', required=True, help='Output unified IRCX_CAP_TABLE_V2 .captab file')
    ap.add_argument(
        '--map',
        default=None,
        help='Optional layer mapping file (<design_layer> <process_layer>) for SECTION XLAYER',
    )
    ap.add_argument(
        '--widths',
        default=None,
        help='Optional drawn nominal widths file (<process_layer> <width_um>); defaults to ITF wmin',
    )
    ap.add_argument(
        '--window',
        type=float,
        default=8.0,
        help='Lateral sampling window in um (default: 8.0; e.g. 10.0 for >=110nm nodes)',
    )
    ap.add_argument(
        '--samples-per-family',
        type=int,
        default=192,
        help='Pattern samples per (master, lower, upper, nl, nr) family (default: 192)',
    )
    ap.add_argument(
        '--max-rank',
        type=int,
        default=1,
        help='Maximum lateral neighbor rank per side, 0..3 (default: 1)',
    )
    ap.add_argument(
        '--threads',
        type=int,
        default=default_threads,
        help=f'OpenMP threads for FDM2D solvers (default: {default_threads})',
    )
    ap.add_argument(
        '--etch',
        action=argparse.BooleanOptionalAction,
        default=True,
        help='Apply ITF capacitive/scalar/VWS etch tables (default: --etch)',
    )
    ap.add_argument('--base-seed', type=int, default=DEFAULT_BASE_SEED, help='RNG seed for base sampling')
    ap.add_argument('--finite-seed', type=int, default=DEFAULT_FINITE_SEED, help='RNG seed for finite sampling')
    ap.add_argument(
        '--max-rejected-fraction',
        type=float,
        default=0.005,
        help='Maximum allowed rejected sample fraction before failing quality gate (default: 0.005)',
    )
    ap.add_argument(
        '--work-dir',
        default=None,
        help='Optional directory to retain intermediate sub-tables and quality reports',
    )
    ap.add_argument(
        '--bin-dir',
        default=None,
        help='Directory containing compiled ircx_* pattern builder executables (auto-detected if omitted)',
    )
    return ap.parse_args(argv)


def main(argv: list[str] | None = None) -> int:
    args = parse_args(argv)
    build_captab_v2(args)
    return 0


if __name__ == '__main__':
    sys.exit(main())
