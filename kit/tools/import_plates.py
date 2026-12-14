#!/usr/bin/env python3
"""Import a user-provided local TSV or JSON file of plates into Plate Guard's local seed.

Does NOT scrape or download anything from external websites.

Usage:
  python3 kit/tools/import_plates.py data/plate_guard/plates.tsv
"""
import argparse
import datetime as dt
import hashlib
import json
import os
import re
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.abspath(os.path.join(HERE, '..', '..'))

PL_TRANS = str.maketrans({
    'ą': 'a', 'ć': 'c', 'ę': 'e', 'ł': 'l', 'ń': 'n', 'ó': 'o', 'ś': 's', 'ź': 'z', 'ż': 'z',
    'Ą': 'A', 'Ć': 'C', 'Ę': 'E', 'Ł': 'L', 'Ń': 'N', 'Ó': 'O', 'Ś': 'S', 'Ź': 'Z', 'Ż': 'Z',
})


def clean_ascii(value):
    if value is None:
        return ''
    text = str(value).translate(PL_TRANS)
    text = text.replace('\t', ' ').replace('\r', ' ').replace('\n', ' ').replace('|', '/')
    return re.sub(r'\s+', ' ', text).strip()


def normalize_plate(value):
    return re.sub(r'[^A-Z0-9]', '', clean_ascii(value).upper())


HEADER_TOKENS = {'PLATE', 'REGISTRATION', 'TABLICA', 'NRREJ', 'NUMER'}


def load_tsv(path):
    records = []
    with open(path, 'r', encoding='utf-8') as f:
        for line in f:
            line = line.strip()
            if not line or line.startswith('#'):
                continue
            cols = line.split('\t')
            plate = normalize_plate(cols[0])
            if plate in HEADER_TOKENS:
                continue
            if len(plate) < 4 or len(plate) > 9:
                continue
            records.append({
                'plate': plate,
                'brand': clean_ascii(cols[1]) if len(cols) > 1 else '',
                'model': clean_ascii(cols[2]) if len(cols) > 2 else '',
                'color': clean_ascii(cols[3]) if len(cols) > 3 else '',
                'county': clean_ascii(cols[4]) if len(cols) > 4 else '',
                'province': clean_ascii(cols[5]) if len(cols) > 5 else '',
                'cameraSet': clean_ascii(cols[6]) if len(cols) > 6 else '',
                'updatedAt': clean_ascii(cols[7]) if len(cols) > 7 else '',
            })
    return records


def load_json(path):
    with open(path, 'r', encoding='utf-8') as f:
        data = json.load(f)
    items = data.get('hydra:member', data) if isinstance(data, dict) else data
    records = []
    if isinstance(items, list):
        for r in items:
            if not isinstance(r, dict):
                continue
            if int(r.get('withdraw') or 0) != 0:
                continue
            plate = normalize_plate(r.get('registration') or r.get('plate'))
            if len(plate) < 4 or len(plate) > 9:
                continue
            records.append({
                'plate': plate,
                'brand': clean_ascii(r.get('brand')),
                'model': clean_ascii(r.get('model')),
                'color': clean_ascii(r.get('color')),
                'county': clean_ascii(r.get('county')),
                'province': clean_ascii(r.get('province')),
                'cameraSet': clean_ascii(r.get('cameraSet')),
                'updatedAt': clean_ascii(r.get('updatedAt')),
            })
    elif isinstance(items, dict):
        for plate_raw, val in items.items():
            plate = normalize_plate(plate_raw)
            if len(plate) < 4 or len(plate) > 9:
                continue
            if isinstance(val, str):
                parts = val.split('|')
                records.append({
                    'plate': plate,
                    'brand': clean_ascii(parts[0]) if len(parts) > 0 else '',
                    'model': clean_ascii(parts[1]) if len(parts) > 1 else '',
                    'color': clean_ascii(parts[2]) if len(parts) > 2 else '',
                    'county': clean_ascii(parts[3]) if len(parts) > 3 else '',
                    'province': clean_ascii(parts[4]) if len(parts) > 4 else '',
                    'cameraSet': '',
                    'updatedAt': '',
                })
    return records


def build_seed(records, seed_dir, source_label='local-tsv'):
    os.makedirs(seed_dir, exist_ok=True)
    by_plate = {}
    for r in records:
        by_plate[r['plate']] = r

    sorted_plates = sorted(by_plate)
    seed_map = {}
    digest_lines = []
    for p in sorted_plates:
        r = by_plate[p]
        val = '|'.join([r['brand'], r['model'], r['color'], r['county'], r['province']])
        seed_map[p] = val
        digest_lines.append(p + '\t' + val)

    sha = hashlib.sha256(('\n'.join(digest_lines) + '\n').encode('utf-8')).hexdigest()
    meta_path = os.path.join(seed_dir, 'meta.json')
    prev_meta = {}
    if os.path.isfile(meta_path):
        try:
            with open(meta_path, 'r', encoding='utf-8') as f:
                prev_meta = json.load(f)
        except Exception:
            prev_meta = {}

    if prev_meta.get('sha256') == sha and prev_meta.get('syncedAt'):
        synced_at = prev_meta['syncedAt']
    else:
        synced_at = dt.datetime.now(dt.timezone.utc).replace(microsecond=0).isoformat().replace('+00:00', 'Z')

    meta = {
        'schema': 1,
        'source': source_label,
        'syncedAt': synced_at,
        'activeCount': len(sorted_plates),
        'sha256': sha,
    }

    seed_path = os.path.join(seed_dir, 'plates.json')
    with open(seed_path + '.tmp', 'w', encoding='utf-8', newline='\n') as f:
        json.dump(seed_map, f, ensure_ascii=False, separators=(',', ':'), sort_keys=True)
    os.replace(seed_path + '.tmp', seed_path)

    with open(meta_path + '.tmp', 'w', encoding='utf-8', newline='\n') as f:
        json.dump(meta, f, indent=2, ensure_ascii=False)
        f.write('\n')
    os.replace(meta_path + '.tmp', meta_path)
    return seed_path, meta


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('input', nargs='?', default=os.path.join(ROOT, 'data', 'plate_guard', 'plates.tsv'))
    parser.add_argument('--seed-dir', default=os.path.join(ROOT, 'apps', 'plate_guard', 'seed'))
    args = parser.parse_args()

    if not os.path.isfile(args.input):
        sys.exit(f'Input file not found: {args.input}')

    records = load_json(args.input) if args.input.lower().endswith('.json') else load_tsv(args.input)
    seed_path, meta = build_seed(records, args.seed_dir, source_label=os.path.basename(args.input))
    print(f'Imported {meta["activeCount"]} records -> {os.path.relpath(seed_path, ROOT)} (sha256={meta["sha256"][:12]})')


if __name__ == '__main__':
    main()
