#!/usr/bin/env python3
"""Verify that an APK contains exactly the shared front-end assets."""
import argparse
from pathlib import Path
from zipfile import ZipFile

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('apk', type=Path)
args = parser.parse_args()
root = Path(__file__).resolve().parents[1]
allowed = {
    'index.html',
    'soc-features.js',
    'soc-context.js',
    'soc-ai-prompts.js',
    'soc-ai-panel.js',
    'soc-features.css',
    'icon.png',
    'reward-wechat.webp',
    'reward-alipay.webp',
}
expected = {f'assets/webroot/{name}' for name in allowed}
with ZipFile(args.apk) as apk:
    actual = [entry for entry in apk.namelist() if entry.startswith('assets/') and not entry.endswith('/')]
    app_assets = [entry for entry in actual if entry.startswith(('assets/webroot/', 'assets/module/', 'assets/app/'))]
    if len(app_assets) != len(expected) or set(app_assets) != expected:
        parser.error(f'Unexpected UI/legacy payload assets: {app_assets}')
    for asset in sorted(expected):
        if apk.read(asset) != (root / asset.removeprefix('assets/')).read_bytes():
            parser.error(f'{asset} does not match repository WebUI')
print(f'PASS {len(expected)} byte-identical UI assets; no legacy payload')
