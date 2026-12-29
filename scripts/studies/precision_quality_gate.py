"""Compare FP32/FP64 selections, using a prepared private library and the FP64 evaluator."""
import argparse
import json
import os
import sqlite3
import statistics
import sys
import uuid
from contextlib import closing
from pathlib import Path

from PIL import Image, ImageDraw, ImageOps

if not __package__:
    sys.path.insert(0, str(Path(__file__).resolve().parents[2]))

from scripts.benchmarks.python.benchmark_backends import run, save
from scripts.common.study_paths import digest, readonly_database


def targets(inputs, folder, tile=(9, 16)):
    size = (tile[0] * 20, tile[1] * 20)
    cases = []
    for name in ('photo', 'screen', 'gradient', 'texture', 'edge', 'scarce'):
        if name in ('photo', 'screen'):
            with Image.open(inputs / ('target3.jpg' if name == 'photo' else '屏幕测试图.png')) as original:
                image = ImageOps.fit(original.convert('RGB'), size)
        else:
            image = Image.new('RGB', size)
            if name == 'edge':
                ImageDraw.Draw(image).polygon([(0, 0), size, (0, size[1])], fill='white')
            elif name == 'scarce':
                # 黑色格在真实库的极暗端仅有少许合法候选；中间色带保证不是全空任务。
                ImageDraw.Draw(image).rectangle((size[0]*2//5, 0, size[0]*3//5-1, size[1]-1), fill=(110, 110, 110))
            else:
                image.putdata([(v, v, v) for y in range(size[1]) for x in range(size[0])
                               for v in [round(255*y/(size[1]-1)) if name == 'gradient' else 45+160*((x//3+y//4) % 2)]])
        path = folder / (name + '.png')
        image.save(path)
        cases.append(dict(id=name, input=str(path), width=size[0], height=size[1],
                          tile_w=tile[0], tile_h=tile[1], sha256=digest(path)))
    return cases


def assess(rows, groups, modes_pair):
    result = []
    for key, modes in groups.items():
        def med(mode, field):
            values = [rows[tag] for tag in modes[mode]]
            return statistics.median(v['neighborhood']['3']['same_pair_rate'] if field == 'repeat' else v[field]
                                     for v in values)
        fields = ('mean', 'p90', 'p99', 'repeat', 'unique_images')
        old, new = ({k: med(mode, k) for k in fields} for mode in modes_pair)
        missing = all(rows[b]['missing'] <= rows[a]['missing'] for a,b in zip(modes[modes_pair[0]], modes[modes_pair[1]]))
        passed = missing and all(new[k] <= 1.03*old[k]+1e-6 for k in fields[:3]) and (
            new['repeat'] <= old['repeat'] + 0.02 and new['unique_images'] >= 0.90*old['unique_images'])
        if modes_pair[0] == 'baseline':
            # 不让三次种子的中位数掩盖同组中一次退化；聚合值仅供报告阅读。
            passed = missing
            for a,b in zip(modes['baseline'], modes['candidate'], strict=True):
                if a.rsplit('-',1)[0] != b.rsplit('-',1)[0]:
                    raise ValueError('unpaired quality samples')
                left, right = rows[a], rows[b]
                passed &= all(right[k] <= left[k]+1e-12 for k in fields[:3]) and (
                    right['neighborhood']['3']['same_pair_rate'] <= left['neighborhood']['3']['same_pair_rate']+1e-12 and
                    right['unique_images'] >= left['unique_images'])
        result.append(dict(group=key, passed=passed, coverage_ok=missing, **dict(zip(modes_pair,(old,new)))))
    return result


def finish(folder, study, evaluation, snapshot, snapshot_sha, prepared_report, match, quality):
    rows = {r['id']: r['quality'] for r in evaluation['runs']}
    if not evaluation['complete'] or len(rows) != len(study['runs']):
        raise ValueError('incomplete quality evaluation')
    modes_pair = ('baseline','candidate') if 'baseline_sha256' in study else ('FP64','FP32')
    groups = {}
    for expected in study['runs']:
        actual = rows[expected['id']]
        if any(actual[key] != expected[key] for key in ('matched', 'missing')):
            raise ValueError(f"{expected['id']}: captured grid does not match reported coverage")
        if digest(expected['selection']) != expected['selection_sha256']:
            raise ValueError(f"{expected['id']}: captured selections changed after evaluation")
        group, mode = expected['id'].rsplit('-', 2)[0], expected['id'].rsplit('-', 1)[1]
        groups.setdefault(group, {key: [] for key in modes_pair})[mode].append(expected['id'])
    if digest(snapshot) != snapshot_sha:
        raise RuntimeError('private source snapshot changed')
    results = assess(rows, groups, modes_pair)
    save(folder / 'gate.json', dict(passed=all(row['passed'] for row in results), groups=results,
        snapshot_sha256=snapshot_sha, prepared_report_sha256=digest(prepared_report),
        match_sha256=digest(match), baseline_sha256=study.get('baseline_sha256'), quality_sha256=digest(quality)))
    return all(row['passed'] for row in results)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for field in ('prepared-run','match','quality','inputs','output'):
        parser.add_argument('--'+field, required=True, type=Path)
    parser.add_argument('--baseline-match', type=Path, help='compare baseline FP32 vs candidate FP32 with strict per-group gates')
    parser.add_argument('--require-device-canny', action='store_true',
                        help='verify that every candidate tile ran template CUDA Canny, not the budget fallback')
    parser.add_argument('--qualify-cuda-template', choices=('portrait-180x320', 'portrait', 'landscape'),
                        help='exercise template device Canny on 400 tiles in the same binary')
    parser.add_argument('--finish-existing', action='store_true',
                        help='validate saved selections and finish an already completed evaluation')
    parser.add_argument('--device', action='append', required=True, help='cpu or a discovered cuda/vulkan/metal device ID')
    args = parser.parse_args()
    if args.qualify_cuda_template and not args.require_device_canny:
        parser.error('--qualify-cuda-template requires --require-device-canny')
    if args.require_device_canny and (not args.baseline_match or args.finish_existing or
                                      any(not d.startswith('cuda:') for d in args.device)):
        parser.error('device Canny verification requires a new CUDA FP32/FP32 comparison')
    previous = json.loads((args.prepared_run / 'report.json').read_bytes())
    snapshot = Path(previous.get('library_snapshot', args.prepared_run / 'library/snapshot.db')).resolve()
    snapshot_sha = digest(snapshot)
    if not previous['complete'] or snapshot_sha != previous.get('snapshot_sha256', snapshot_sha):
        raise ValueError('need an unchanged, completed private snapshot')
    if args.qualify_cuda_template:
        expected = {'portrait-180x320': ('180', '320'), 'portrait': ('270', '480'),
                    'landscape': ('320', '180')}[args.qualify_cuda_template]
        with readonly_database(snapshot) as db:
            shape = dict(db.execute("SELECT key,value FROM meta WHERE key IN ('feature_w','feature_h')"))
        if (shape.get('feature_w'), shape.get('feature_h')) != expected:
            parser.error(f'the template trial requires a {"x".join(expected)} library')
    folder = args.output.resolve()
    if args.finish_existing:
        study = json.loads((folder / 'study.json').read_bytes())
        if 'baseline_sha256' in study:
            provenance = study if 'match_sha256' in study else json.loads((folder/'gate.json').read_bytes())
            if (not args.baseline_match or digest(args.baseline_match) != study['baseline_sha256'] or
                    digest(args.match) != provenance['match_sha256'] or digest(args.quality) != provenance['quality_sha256'] or
                    snapshot_sha != provenance['snapshot_sha256']):
                raise ValueError('cannot resume with different binaries or snapshot')
        evaluation = json.loads((folder / 'evaluation.json').read_bytes())
        passed = finish(folder, study, evaluation, snapshot, snapshot_sha, args.prepared_run / 'report.json',
                        args.match, args.quality)
        return 0 if passed else 2
    folder.mkdir(parents=True, exist_ok=False)
    database = snapshot.with_name('quality-' + uuid.uuid4().hex + '.db')
    with readonly_database(snapshot) as src, closing(sqlite3.connect(database)) as dest:
        src.backup(dest)
    tile = (16, 9) if args.qualify_cuda_template == 'landscape' else (9, 16)
    study = dict(snapshot=str(database), oracle=False, cases=targets(args.inputs, folder, tile), runs=[])
    environments = {}
    if args.qualify_cuda_template:
        study['cuda_template'] = args.qualify_cuda_template
        environments = {label: {**os.environ, 'MOSAICRAFT_BENCH_CUDA_TARGET': choice}
                        for label, choice in (('baseline', 'legacy'), ('candidate', 'qualify-templates'))}
    labels = ('baseline','candidate') if args.baseline_match else ('FP64','FP32')
    if args.baseline_match:
        study.update(baseline_sha256=digest(args.baseline_match), match_sha256=digest(args.match),
                     quality_sha256=digest(args.quality), snapshot_sha256=snapshot_sha)
    groups = {}
    for device in args.device:
        backend = device.split(':')[0]
        for case in study['cases']:
            for top in (1,10):
                group = f"{device.replace(':','-')}-{case['id']}-top{top}"
                groups[group] = {label: [] for label in labels}
                for seed in (42, 20261110, 20261111):
                    for label in labels:
                        mode = 'FP32' if args.baseline_match else label
                        binary = args.baseline_match if label == 'baseline' else args.match
                        tag = f'{group}-{seed}-{label}'
                        output = folder / (tag+'.png')
                        request = dict(inputPath=case['input'], dbPath=str(database), outputPath=str(output),
                            outW=case['width'],outH=case['height'], tileW=tile[0],tileH=tile[1],
                            nativeTileW=tile[0],nativeTileH=tile[1],
                            topNRandom=top, candidates=150,lRange=21 if case['id']=='scarce' else 255,
                            seed=seed, backend=backend,device=device,scoreMode=mode,threads=0,
                            resourceMonitor=False,analyze=False,generatePreview=False,format='png')
                        req, summary = folder/(tag+'.request.json'), folder/(tag+'.summary.json')
                        save(req, request)
                        flags = ['--allow-unmatched'] if case['id'] == 'scarce' else []
                        detail = [] if args.require_device_canny else ['--no-detail']
                        run([binary,req,'--match-only',*flags,'--seed',seed,*detail,'--summary',summary],
                            folder/(tag+'.log'), env=environments.get(label))
                        actual = json.loads(summary.read_bytes())
                        scorer = 'cpu' if mode=='FP64' and backend in ('metal','vulkan') else backend
                        # match-only 的 failed 是未匹配格数，不是退出状态；稀缺场景由逐种子覆盖率门槛验收。
                        if (actual['failed'] and case['id'] != 'scarce') or actual['warnings'] or (
                                actual['device'] != device or scorer not in actual['score_backend'] or
                                actual['score_mode'] != mode or not actual['kernel'] or backend not in actual['feature_backend']):
                            raise ValueError(f'{tag}: unexpected execution path')
                        if args.require_device_canny:
                            tiles = actual['width'] * actual['height']
                            observed = actual['metrics'].get('deviceCannyTiles', 0 if label == 'baseline' else None)
                            if not tiles or observed != (tiles if label == 'candidate' else 0):
                                raise ValueError(f'{tag}: unexpected number of device Canny tiles: {observed}')
                        selection = Path(str(output)+'.indices.bin')
                        study['runs'].append(dict(id=tag,case=case['id'],selection=str(selection),selection_sha256=digest(selection),
                            matched=actual['matched'], missing=actual['failed'], kernel=actual['kernel']))
                        groups[group][label].append(tag)
                print(group,flush=True)
    save(folder/'study.json',study)
    run([args.quality,folder/'study.json',folder/'evaluation.json'],folder/'evaluation.log')
    evaluation=json.loads((folder/'evaluation.json').read_bytes())
    passed = finish(folder, study, evaluation, snapshot, snapshot_sha, args.prepared_run / 'report.json',
                    args.match, args.quality)
    return 0 if passed else 2


if __name__ == '__main__':
    raise SystemExit(main())
