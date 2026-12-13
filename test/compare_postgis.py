#!/usr/bin/env python3
"""Compare immutable polygonization outputs in PostGIS, in bounded ID batches."""
import argparse
import json
import os
import time
from pathlib import Path
import psycopg2

TABLES = ('contrek_polygons', 'gdal_polygons')


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--batch-size', type=int, default=100000)
    p.add_argument('--report', default='comparison_postgis.json')
    p.add_argument('--resume', action='store_true')
    p.add_argument('--dsn', default='', help='Defaults to PG* environment variables')
    a = p.parse_args()
    if a.batch_size < 1:
        p.error('--batch-size must be positive')
    report = Path(a.report)
    def save(state):
        tmp = report.with_name(report.name + '.tmp')
        tmp.write_text(json.dumps(state, indent=2) + '\n')
        os.replace(tmp, report)
    started = time.monotonic()
    with psycopg2.connect(a.dsn) as db:
        with db.cursor() as cur:
            signature = {}
            for t in TABLES:
                print(f'Preparing {t}...', flush=True)
                cur.execute(f'CREATE UNIQUE INDEX IF NOT EXISTS {t}_verify_id ON public.{t} (id)')
                cur.execute(f'CREATE INDEX IF NOT EXISTS {t}_verify_geom ON public.{t} USING gist (geom)')
                cur.execute(f'ANALYZE public.{t}')
                cur.execute(f"SELECT 'public.{t}'::regclass::oid, pg_relation_filenode('public.{t}'::regclass), count(*), min(id), max(id) FROM public.{t}")
                signature[t] = list(cur.fetchone())
            db.commit()
            if a.resume:
                state = json.loads(report.read_text())
                if state['signature'] != signature:
                    raise RuntimeError('Tables changed; start a new validation without --resume')
            else:
                state = {'signature': signature, 'status': 'RUNNING', 'tables': {t: dict(last_id=None, processed=0, holes=0, invalid=0, missing=0, multiplicity_mismatch=0, samples=[]) for t in TABLES}}
            state['status'] = 'RUNNING'
            save(state)
            # Keep source tables stable throughout this invocation. No commits inside the scan.
            cur.execute('LOCK TABLE public.contrek_polygons, public.gdal_polygons IN SHARE MODE')
            for t, other in (TABLES, TABLES[::-1]):
                s = state['tables'][t]
                while True:
                    # CASE prevents ST_Equals on invalid input. Exact envelope equality
                    # is a necessary condition, not a substitute for ST_Equals.
                    sql = f'''
                    WITH batch AS MATERIALIZED (
                      SELECT id, class_id, geom, COALESCE(ST_IsValid(geom,0) AND NOT ST_IsEmpty(geom) AND class_id IS NOT NULL,false) AS valid
                      FROM public.{t} WHERE (%s::bigint IS NULL OR id > %s::bigint)
                      ORDER BY id LIMIT %s
                    ), checked AS MATERIALIZED (
                      SELECT b.id, b.valid, ST_NumInteriorRings(b.geom) AS holes,
                        CASE WHEN b.valid THEN (
                          SELECT count(*) FROM public.{other} g
                          WHERE g.class_id=b.class_id AND g.geom && b.geom
                            AND g.geom ~= b.geom
                            AND CASE WHEN ST_IsValid(g.geom,0) THEN ST_Equals(g.geom,b.geom) ELSE false END
                        ) ELSE 0 END AS n_other,
                        CASE WHEN b.valid THEN (
                          SELECT count(*) FROM public.{t} g
                          WHERE g.class_id=b.class_id AND g.geom && b.geom
                            AND g.geom ~= b.geom
                            AND CASE WHEN ST_IsValid(g.geom,0) THEN ST_Equals(g.geom,b.geom) ELSE false END
                        ) ELSE 0 END AS n_self
                      FROM batch b
                    )
                    SELECT count(*), max(id), COALESCE(sum(holes),0),
                      count(*) FILTER (WHERE NOT valid),
                      count(*) FILTER (WHERE valid AND n_other=0),
                      count(*) FILTER (WHERE valid AND n_other>0 AND n_self<>n_other),
                      ARRAY(SELECT id FROM checked WHERE NOT valid OR n_other<>n_self OR n_other=0 ORDER BY id LIMIT 20)
                    FROM checked
                    '''
                    cur.execute(sql, (s['last_id'], s['last_id'], a.batch_size))
                    n, last, holes, invalid, missing, mismatch, samples = cur.fetchone()
                    if not n:
                        break
                    s['last_id'] = last
                    for key, value in zip(('processed','holes','invalid','missing','multiplicity_mismatch'), (n,holes,invalid,missing,mismatch)):
                        s[key] += value
                    s['samples'] = (s['samples'] + samples)[:100]
                    save(state)
                    print(f"{t}: {s['processed']:,}/{signature[t][2]:,} | invalid={s['invalid']:,} missing={s['missing']:,} multiplicity={s['multiplicity_mismatch']:,}", flush=True)
            x,y = (state['tables'][t] for t in TABLES)
            passed = all(s['processed']==signature[t][2] and not any(s[k] for k in ('invalid','missing','multiplicity_mismatch')) for t,s in state['tables'].items()) and x['processed']==y['processed'] and x['holes']==y['holes']
            state['status'] = 'PASS' if passed else 'FAIL'
            state['elapsed_this_run_seconds'] = round(time.monotonic()-started,2)
            save(state)
            print(json.dumps(state, indent=2))
            return 0 if passed else 1

if __name__ == '__main__':
    raise SystemExit(main())
