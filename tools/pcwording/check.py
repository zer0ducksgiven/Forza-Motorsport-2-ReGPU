"""Checks a language's PC wording rules (rules/<LANG>.json: [[from, to], ...], applied in order to every string).

  py -3 -X utf8 tools/pcwording/check.py <LANG> [--all]

Prints each string the rules change (before, after), then problems: a string that would grow (the overlay
rewrites in place, so it can't), and strings that still name the console, Xbox LIVE or System Link
(--all lists every leftover, not only ones the rules touched). Game names, car names, decals and bios are left out.
"""
import json, os, re, sys, zipfile
HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
sys.path.insert(0, os.path.join(ROOT, 'launcher'))
import strtable

SKIP = ('data_car.str', 'livery_decals.str', 'aiplayers.str', 'list_carmake.str')
LEFT = re.compile(r'Xbox 360|Xbox LIVE|Xbox Live|System Link|Systemlink|Dashboard|konsol|konzol|Połączenie systemowe|Přímé propojení|přímého propojení|Rendszer kapcsolat|rendszer kapcsolat|consol|console|主机|主機|本体|콘솔|コンソール|ハード ?ディスク|メモリー ?ユニット|Memory Unit|ダッシュボード|システム ?リンク|대시보드|시스템 연결|메모리 유닛|하드 드라이브|设置画面|系统连接|硬盘|存储单元|記憶匣|硬碟|系統連線', re.I)


def tables(lang):
    zips = [os.path.join(ROOT, 'game', 'Media', 'StringTables', lang + '.zip')]
    for z in os.listdir(os.path.join(ROOT, 'game', 'Media', 'StringTables')):
        if z.lower() == lang.lower() + '.zip':
            zips = [os.path.join(ROOT, 'game', 'Media', 'StringTables', z)]
    for p in zips:
        z = zipfile.ZipFile(p)
        for f in z.namelist():
            if f.lower().endswith('.str') and f.lower() not in SKIP:
                yield f, z.read(f)
    tu = os.path.expanduser('~/Documents/fm2/update/media.zip')
    if os.path.exists(tu):
        z = zipfile.ZipFile(tu)
        for f in z.namelist():
            low = f.lower()
            if low.startswith('stringtables/' + lang.lower() + '/') and low.endswith('.str') and os.path.basename(low) not in SKIP:
                yield 'TU/' + f[13:], z.read(f)


def main():
    lang = sys.argv[1]
    every = '--all' in sys.argv
    rules = json.load(open(os.path.join(HERE, 'rules', lang.upper() + '.json'), encoding='utf-8'))
    grew, left, n = [], [], 0
    for name, data in tables(lang):
        t = strtable.Table(data)
        for k, s in t.strings.items():
            new = s
            for a, b in rules:
                new = new.replace(a, b)
            if new != s:
                n += 1
                print(f'{name} {k}\n  - {s!r}\n  + {new!r}')
                if len(new.encode('utf-16-le')) > len(s.encode('utf-16-le')):
                    grew.append(f'{name} {k}: +{(len(new) - len(s))} chars')
            if LEFT.search(new) and (every or new != s):
                left.append(f'{name} {k}: {new!r}'[:300])
    print(f'\n{n} strings changed')
    print(f'{len(grew)} would grow (must be 0):', *grew, sep='\n  ')
    print(f'{len(left)} still name the console/Xbox LIVE/System Link:', *left, sep='\n  ')


main()
