"""Time actual build and add, verifying logical rows and per-image features after each task."""
import argparse
import hashlib
import json
import random
import sqlite3
import subprocess
import sys
import tempfile
import time
from contextlib import closing
from pathlib import Path

if not __package__:
    sys.path.insert(0, str(Path(__file__).resolve().parents[3]))

from scripts.benchmarks.python.benchmark_backends import balanced_orders, extend_pairs, save, summarize
from scripts.common.study_paths import digest, readonly_database


def library_image_rows(db, root):
    # Dual layouts are a benchmark-only compatibility reader.
    blob_layout = bool(db.execute("SELECT 1 FROM sqlite_master WHERE name='image_features'").fetchone())
    scalar = 'SELECT id,file_path,file_hash,avg_l,avg_a,avg_b,edge_density,feature_version,use_count,'
    query = (scalar + 'f.grid_lab,f.tiny,f.lbp FROM images JOIN image_features f ON id=f.image_id ORDER BY id'
             if blob_layout else scalar + 'grid_lab,tiny_path,lbp_path FROM images ORDER BY id')
    for row in db.execute(query):
        yield row if blob_layout else (*row[:-2], *((root / path).read_bytes()[16:] for path in row[-2:]))


def logical_rows(root):
    h = hashlib.sha256()
    photo_bytes = 0
    with readonly_database(root/'mosaicraft.db') as db:
        for values in library_image_rows(db, root):
            photo_bytes += (root / values[1]).stat().st_size
            for value in values:
                payload = value if isinstance(value, bytes) else repr(value).encode()
                h.update(len(payload).to_bytes(4, 'little'))
                h.update(payload)
        count, = db.execute('SELECT COUNT(*) FROM images').fetchone()
    return h.hexdigest(), count, photo_bytes


def main():
    p = argparse.ArgumentParser(description=__doc__)
    for k in ('baseline','candidate','inputs','append','output'):
        p.add_argument('--'+k,type=Path,required=True)
    p.add_argument('--threads',type=int,default=0)
    p.add_argument('--rounds',type=int,default=8); p.add_argument('--warmups',type=int,default=2)
    p.add_argument('--extend',type=Path,help='keep measured build/add pairs from this completed report')
    a = p.parse_args()
    if a.rounds < 1 or a.warmups < 0:
        p.error('invalid sample counts')
    out = a.output.resolve(); out.mkdir(parents=True,exist_ok=False)
    bins = [a.baseline.resolve(),a.candidate.resolve()]; inputs = [a.inputs.resolve(),a.append.resolve()]
    if not all(x.is_dir() for x in inputs):
        p.error('supply two separate nonempty source directories')
    variants = [dict(id=k,sha256=digest(b)) for k,b in zip(('baseline','candidate'),bins)]
    data = dict(reference='baseline', variants=variants,cases=[dict(id=k) for k in ('build','add')],samples=[],
                complete=False,threads=a.threads,exploratory=a.rounds<8 or a.warmups<2,
                sources=[{x.name:digest(x) for x in sorted(d.iterdir()) if x.is_file()} for d in inputs])
    offset,warm_offset=extend_pairs(data,a.extend,a.rounds)
    reference={}
    for row in data['samples']:
        if row['logical_sha256'] != reference.setdefault(row['case'],row['logical_sha256']):
            raise ValueError('inconsistent historical logical rows')
    orders = balanced_orders(2,a.rounds-offset,random.Random(29+offset))
    for phase,first,n in [('warmup',warm_offset,a.warmups),('measured',offset,a.rounds-offset)]:
        for r in range(first,first+n):
            for i in orders[(r-first)%len(orders)]:
                name = variants[i]['id']; previous = 0
                # 每对有独立新图库；追加沿用该构建的事务和身份，不向原图目录写入。
                with tempfile.TemporaryDirectory(dir=out) as work:
                    root = Path(work)/'library'
                    for verb, flag, src in zip(('build','add'),('-o','-l'),inputs):
                        tag = f'{phase}-{r}-{verb}-{name}'
                        cmd = [bins[i],'library',verb,src,flag,root,'--threads',str(a.threads),'--backend','cpu','--json']
                        with (out/(tag+'.log')).open('wb') as log:
                            start=time.perf_counter(); result=subprocess.run(cmd,stdout=subprocess.PIPE,stderr=log,check=True)
                            wall=(time.perf_counter()-start)*1000
                        res=json.loads(result.stdout); save(out/(tag+'.json'),res)
                        sig,count,photo_bytes=logical_rows(root)
                        if not res['ok'] or res['warningCount'] or count <= previous or reference.setdefault(verb,sig) != sig:
                            raise ValueError(tag+': incomplete or inequivalent library')
                        rows=count-previous; previous=count
                        data['samples'].append(dict(phase=phase,round=r,variant=name,case=verb,logical_sha256=sig,
                            rows=rows,photo_bytes=photo_bytes,images_per_second=rows*1000/wall,metrics=dict(processWallMs=wall)))
                        save(out/'report.json',data); print(tag,round(wall),rows,flush=True)
    data.update(complete=True,summary=summarize(data)); save(out/'report.json',data)

if __name__=='__main__':
    main()
