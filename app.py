"""Local classroom LPG monitoring dashboard. Python 3.9+, no pip packages."""
from __future__ import annotations
import argparse
import csv
import hashlib
import io
import json
import math
import os
import random
import re
import sqlite3
import statistics
import threading
import time
from contextlib import contextmanager
from pathlib import Path
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from urllib.parse import quote, urlencode, urlsplit, parse_qs
from urllib.request import Request, urlopen
from urllib.error import HTTPError, URLError

BASE = Path(__file__).resolve().parent
DB_PATH = BASE / 'data' / 'monitor.sqlite3'
CONFIG_PATH = BASE / 'config.json'
CONFIG = json.loads(CONFIG_PATH.read_text(encoding='utf-8-sig'))
EMPTY = float(CONFIG.get('empty_cylinder_kg', 2))
CAPACITY = float(CONFIG.get('full_gas_kg', 5))
if not (math.isfinite(EMPTY) and math.isfinite(CAPACITY) and EMPTY >= 0 and CAPACITY > 0):
    raise ValueError('Invalid cylinder configuration')
DEVICE = str(CONFIG.get('device_id', 'lpg01'))
if not re.fullmatch(r'[A-Za-z0-9_-]{1,64}', DEVICE):
    raise ValueError('device_id must contain only letters, digits, underscores or hyphens')
DB_URL = str(CONFIG.get('firebase_database_url', '')).rstrip('/')
SCOPE = 'live_' + hashlib.sha256((DB_URL+'|'+str(CONFIG.get('firebase_email',''))+'|'+DEVICE).encode()).hexdigest()[:14]
FB_CONFIGURED = all(str(CONFIG.get(k, '')).strip() for k in ('firebase_api_key','firebase_database_url','firebase_email','firebase_password'))
TG_CONFIGURED = bool(re.fullmatch(r'[0-9]+:[A-Za-z0-9_-]+', str(CONFIG.get('telegram_bot_token',''))) and re.fullmatch(r'-?[0-9]+|@[A-Za-z0-9_]+', str(CONFIG.get('telegram_chat_id',''))))
LOCK = threading.RLock()
STOP = threading.Event()
LIVE = {'connection':'not configured' if not FB_CONFIGURED else 'connecting', 'detail':'Add your Firebase email and password in config.json.' if not FB_CONFIGURED else 'Waiting for Firebase authentication.', 'history_detail':'', 'last_sync':None, 'received':None}
DEMO = {'scenario':'normal', 'sequence':0}
SCENARIOS = {'normal':(3.5,440), 'low':(0.75,460), 'critical':(0.25,470), 'gas':(3.5,2850), 'fault':(None,0)}
STARTED = int(time.time())
PORT = 5000
LAST_TEST = 0.0

@contextmanager
def db():
    conn=sqlite3.connect(DB_PATH, timeout=10)
    conn.row_factory=sqlite3.Row
    try:
        yield conn
        conn.commit()
    finally:
        conn.close()

def init_db():
    DB_PATH.parent.mkdir(exist_ok=True)
    with db() as conn:
        conn.execute('PRAGMA journal_mode=WAL')
        conn.executescript('''
        CREATE TABLE IF NOT EXISTS readings (
          scope TEXT NOT NULL, record_id TEXT NOT NULL, ts REAL NOT NULL,
          remaining REAL, payload TEXT NOT NULL, PRIMARY KEY(scope, record_id));
        CREATE INDEX IF NOT EXISTS reading_time ON readings(scope, ts);
        CREATE TABLE IF NOT EXISTS events (
          scope TEXT NOT NULL, event_id TEXT NOT NULL, ts REAL NOT NULL,
          title TEXT NOT NULL, detail TEXT NOT NULL, simulated INTEGER NOT NULL,
          PRIMARY KEY(scope,event_id));
        CREATE INDEX IF NOT EXISTS event_time ON events(scope,ts);
        ''')

def number(value):
    if isinstance(value,bool) or not isinstance(value,(int,float)) or not math.isfinite(value):
        return None
    return float(value)

def timestamp(raw, fallback=None):
    epoch=number(raw.get('sampled_epoch_s'))
    upload=number(raw.get('uploaded_at'))
    if epoch and 1_600_000_000 < epoch < time.time()+300:
        return epoch
    if upload and 1_600_000_000_000 < upload < (time.time()+300)*1000:
        return upload/1000
    return time.time() if fallback is None else fallback

def normalize(raw, source):
    hx=raw.get('hx711_ready') is True
    calibrated=raw.get('calibrated') is True
    weight=number(raw.get('weight_kg'))
    valid=hx and calibrated and raw.get('weight_valid') is True and weight is not None and 0<=weight<=20
    cylinder=valid and raw.get('cylinder_present') is True
    remaining=number(raw.get('remaining_gas_kg')) if cylinder else None
    pct=number(raw.get('gas_percentage')) if cylinder else None
    consumed=number(raw.get('consumed_gas_kg')) if cylinder else None
    if remaining is not None and remaining<0: remaining=None
    if pct is not None and not 0<=pct<=100: pct=None
    if consumed is not None and consumed<0: consumed=None
    ready=raw.get('mq2_ready') is True
    mq=number(raw.get('mq2_adc'))
    if mq is not None and not 0<=mq<=4095: mq=None
    warning=ready and raw.get('gas_warning') is True
    demo_test=raw.get('demo_test') is True
    low=bool(cylinder and pct is not None and pct<=20)
    urgent=bool(cylinder and pct is not None and pct<=10)
    if warning: status='HIGH GAS RESPONSE'
    elif demo_test: status='DEVICE DEMO WARNING'
    elif not hx: status='HX711 ERROR'
    elif not calibrated: status='CALIBRATION REQUIRED'
    elif not valid: status='WEIGHT UNAVAILABLE'
    elif not cylinder: status='NO CYLINDER'
    elif urgent: status='REFILL URGENT'
    elif low: status='LOW GAS'
    elif not ready: status='MQ2 WARMING UP'
    elif mq == 0: status='MQ2 ZERO RESPONSE'
    else: status='MONITORING'
    return {
        'source':source,'ts':timestamp(raw, fallback=0 if source=='live' else None),'uploaded_at':number(raw.get('uploaded_at')),
        'boot_id':str(raw.get('boot_id',''))[:80],'sequence':raw.get('sequence'),
        'hx711_ready':hx,'hx711_raw':number(raw.get('hx711_raw')) if hx else None,
        'calibrated':calibrated,'weight_valid':valid,'cylinder_present':cylinder,
        'weight_kg':weight if valid else None,'remaining_gas_kg':remaining,'consumed_gas_kg':consumed,
        'gas_percentage':pct,'mq2_adc':int(mq) if mq is not None else None,'mq2_ready':ready,
        'gas_warning':warning,'demo_test':demo_test,'low_gas':low,'refill_urgent':urgent,
        'status':status
    }

def record_id(raw, sample):
    if raw.get('boot_id') and isinstance(raw.get('sequence'),int):
        return str(raw['boot_id']) + ':' + str(raw['sequence'])
    return hashlib.sha256(json.dumps(raw, sort_keys=True).encode()).hexdigest()

def save_reading(scope, reading, ident):
    with db() as conn:
        conn.execute('INSERT OR IGNORE INTO readings VALUES (?,?,?,?,?)',
                     (scope,ident,reading['ts'],reading['remaining_gas_kg'],json.dumps(reading,allow_nan=False)))

def add_event(scope, ident, ts, title, detail, simulated=False):
    with db() as conn:
        conn.execute('INSERT OR IGNORE INTO events VALUES (?,?,?,?,?,?)',
                     (scope,ident,ts,str(title)[:100],str(detail)[:400],int(simulated)))

def scope_for(mode):
    return 'demo' if mode=='demo' else SCOPE

def recent(scope, limit=120):
    with db() as conn:
        rows=conn.execute('SELECT payload FROM readings WHERE scope=? ORDER BY ts DESC LIMIT ?', (scope,limit)).fetchall()
    return [json.loads(r['payload']) for r in rows]

def event_rows(scope, limit=60):
    with db() as conn:
        rows=conn.execute('SELECT ts,title,detail,simulated FROM events WHERE scope=? ORDER BY ts DESC LIMIT ?', (scope,limit)).fetchall()
    return [dict(r) for r in rows]

def demo_raw(remaining, mq, ts, seq, warning=False):
    valid=remaining is not None
    pct=100*remaining/CAPACITY if valid else None
    return {'boot_id':'demo-'+str(STARTED),'sequence':seq,'sampled_epoch_s':ts,'uploaded_at':int(ts*1000),
        'hx711_ready':valid,'calibrated':valid,'weight_valid':valid,'cylinder_present':valid,
        'weight_kg':round(EMPTY+remaining,3) if valid else None,'remaining_gas_kg':remaining,
        'consumed_gas_kg':round(CAPACITY-remaining,3) if valid else None,'gas_percentage':pct,
        'mq2_adc':mq,'mq2_ready':valid,'gas_warning':warning,'demo_test':False}

def dataset():
    with (BASE/'demo_dataset.csv').open(newline='',encoding='utf-8') as f:
        return [(float(r['day']), float(r['remaining_gas_kg'])*CAPACITY/5, int(r['mq2_adc'])) for r in csv.DictReader(f)]

def seed_demo():
    data=dataset()
    with db() as conn:
        exists=conn.execute("SELECT 1 FROM readings WHERE scope='demo' LIMIT 1").fetchone()
    if exists: return
    end=time.time()-120
    for d,kg,mq in data:
        ts=end-(data[-1][0]-d)*86400
        r=normalize(demo_raw(kg,mq,ts,int(d)), 'demo')
        save_reading('demo',r,'seed:'+str(d))
    add_event('demo','seed:ready',end,'Demo dataset loaded','Synthetic consumption history for the classroom demonstration.',True)

def demo_tick(scenario=None):
    with LOCK:
        if scenario is not None: DEMO['scenario']=scenario
        sc=DEMO['scenario']
        DEMO['sequence']+=1
        seq=DEMO['sequence']
        rem,mq=SCENARIOS[sc]
        ts=time.time()
        rem=round(max(0, min(CAPACITY, rem*CAPACITY/5+random.uniform(-0.009,0.009))),3) if rem is not None else None
        mq=max(0,min(4095,mq+(random.randrange(-14,15) if sc!='fault' else 0)))
        raw=demo_raw(rem,mq,ts,seq,sc=='gas')
        row=normalize(raw,'demo')
        save_reading('demo',row,'run:'+str(STARTED)+':'+str(seq))
        if scenario is not None:
            add_event('demo','scenario:'+str(STARTED)+':'+str(seq),ts,row['status'],
                      'Simulated '+scenario+' scenario. No physical alarm or supplier booking.',True)
    return row

def demo_worker():
    while not STOP.wait(5):
        try: demo_tick()
        except Exception: pass

class RemoteError(Exception):
    pass

def request_json(url, body=None):
    data=json.dumps(body).encode('utf-8') if body is not None else None
    req=Request(url,data=data,headers={'Content-Type':'application/json','Accept':'application/json'},method='POST' if data else 'GET')
    try:
        with urlopen(req,timeout=8) as response:
            return json.loads(response.read(8_000_000).decode('utf-8'))
    except HTTPError as e:
        # Do not include the URL (which may contain credentials) in logs.
        raise RemoteError('HTTP '+str(e.code)) from None
    except (URLError,TimeoutError,OSError,ValueError):
        raise RemoteError('Network or response error') from None

def firebase_worker():
    if not FB_CONFIGURED: return
    if not re.fullmatch(r'https://[A-Za-z0-9.-]+\.(firebaseio\.com|firebasedatabase\.app)',DB_URL):
        with LOCK: LIVE.update(connection='configuration error',detail='Use the Firebase Realtime Database HTTPS URL in config.json.')
        return
    token=None
    uid=None
    renew_at=0
    last_history=0
    while not STOP.is_set():
        try:
            if token is None or time.time()>=renew_at:
                result=request_json('https://identitytoolkit.googleapis.com/v1/accounts:signInWithPassword?'+urlencode({'key':CONFIG['firebase_api_key']}),
                         {'email':CONFIG['firebase_email'],'password':CONFIG['firebase_password'],'returnSecureToken':True})
                token=result['idToken']; uid=result['localId']
                renew_at=time.time()+3000
            base=DB_URL+'/devices/'+quote(uid,safe='')+'/'+quote(DEVICE,safe='')
            def read_node(name, query=None):
                q={'auth':token}
                if query: q.update(query)
                return request_json(base+'/'+name+'.json?'+urlencode(q))
            raw=read_node('latest')
            if isinstance(raw,dict):
                reading=normalize(raw,'live')
                save_reading(SCOPE,reading,record_id(raw,reading))
                with LOCK: LIVE.update(connection='connected',detail='Firebase latest reading received.',last_sync=time.time(),received=reading)
            else:
                with LOCK: LIVE.update(connection='waiting',detail='No latest reading. Check device ID and use the same Firebase account as the ESP32.',last_sync=time.time(),received=None)
            if time.time()-last_history>120:
                last_history=time.time()
                try:
                    args={'orderBy':json.dumps('uploaded_at'),'limitToLast':250}
                    history=read_node('history',args)
                    if isinstance(history,dict):
                        for key,value in history.items():
                            if isinstance(value,dict):
                                row=normalize(value,'live')
                                save_reading(SCOPE,row,record_id(value,row))
                    events=read_node('events',args)
                    if isinstance(events,dict):
                        for key,value in events.items():
                            if not isinstance(value,dict): continue
                            add_event(SCOPE,'firebase:'+str(key),timestamp(value),value.get('event','Device event'),
                                      'ESP32 event received from Firebase.',value.get('simulated_event') is True)
                    with LOCK: LIVE['history_detail']='Firebase history and events synced.'
                except RemoteError:
                    with LOCK: LIVE['history_detail']='Live monitoring works. To import Firebase history/events, publish firebase_rules.json (adds indexes), then wait two minutes.'
        except (RemoteError,KeyError,TypeError,ValueError) as exc:
            message=str(exc) if isinstance(exc,RemoteError) else 'Invalid authentication or data response'
            with LOCK: LIVE.update(connection='error',detail=message+'. Check Wi-Fi, Firebase email/password and rules.')
            if message in ('HTTP 401','HTTP 403','HTTP 400'): token=None
        STOP.wait(10)

# Ordinary least-squares regression: remaining gas = intercept + slope * elapsed days.
# Demo trains only on bundled synthetic data. Live trains only on stored real measurements.
def fit(points):
    n=len(points)
    if n<3: return None
    x=[p[0] for p in points]; y=[p[1] for p in points]
    xm=statistics.mean(x); ym=statistics.mean(y)
    denom=sum((v-xm)**2 for v in x)
    if denom<=0: return None
    slope=sum((a-xm)*(b-ym) for a,b in points)/denom
    intercept=ym-slope*xm
    if slope>=-0.005: return None
    sse=sum((b-(intercept+slope*a))**2 for a,b in points)
    sst=sum((b-ym)**2 for b in y)
    r2=1-sse/sst if sst>0 else None
    return {'rate':-slope,'r2':r2,'n':n}

def live_training_points():
    # Last valid record per UTC day. This preserves multi-day history even at high sample rates.
    with db() as conn:
        rows=conn.execute('''
          SELECT ts,remaining FROM readings WHERE scope=? AND remaining IS NOT NULL
          AND ts >= ? ORDER BY ts ASC''',(SCOPE,time.time()-60*86400)).fetchall()
    # Keep only the most recent consumption cycle: a noticeable increase means possible refill.
    daily={}
    previous=None
    for row in rows:
        value=float(row['remaining'])
        if value<0 or value>CAPACITY+0.1: continue
        if previous is not None and value-previous>max(.3,CAPACITY*.06): daily={}
        daily[int(row['ts']//86400)]=(row['ts'],value)
        previous=value
    series=list(daily.values())[-30:]
    if len(series)<3 or series[-1][0]-series[0][0]<2*86400: return []
    start=series[0][0]
    return [((ts-start)/86400,kg) for ts,kg in series]

def forecast(mode, reading, stale):
    source='Bundled synthetic training data' if mode=='demo' else 'Stored live daily measurements'
    base={'method':'Ordinary least-squares linear regression','source':source,'rate_kg_day':None,'days_to_refill':None,'days_to_empty':None,'r2':None,'samples':0,'target_kg':CAPACITY*.2,'note':''}
    if not reading or reading['remaining_gas_kg'] is None or stale:
        return dict(base,note='Waiting for a valid, recent calibrated cylinder weight.')
    points=[(d,kg) for d,kg,_ in dataset()] if mode=='demo' else live_training_points()
    model=fit(points); base['samples']=len(points)
    if model is None:
        return dict(base,note='Collect at least three valid daily measurements spanning two days in the current consumption cycle, with a decreasing weight trend.')
    remaining=reading['remaining_gas_kg']; rate=model['rate']
    if remaining>CAPACITY+0.1:
        return dict(base,note='Check cylinder capacity in config.json against the ESP32 settings.')
    base.update(rate_kg_day=round(rate,3),days_to_refill=round(max(0,remaining-CAPACITY*.2)/rate,1),
                days_to_empty=round(remaining/rate,1), r2=round(model['r2'],3) if model['r2'] is not None else None,
                note='Illustrative forecast, not a safety decision or supplier booking.')
    return base

def state(mode):
    scope=scope_for(mode); rows=recent(scope)
    with LOCK:
        connection=dict(LIVE)
        scenario=DEMO['scenario']
    if mode=='live':
        row=connection.get('received') or (rows[0] if rows else None)
        # A successful cloud request is NOT a valid HX711 reading.
        stale=not row or connection['connection']!='connected' or time.time()-row['ts']>45
    else:
        row=rows[0] if rows else demo_tick()
        stale=False
    with db() as conn:
        count=conn.execute('SELECT COUNT(*) FROM readings WHERE scope=?',(scope,)).fetchone()[0]
    return {'mode':mode,'reading':row,'stale':stale,'history':list(reversed(rows[:40])),
            'events':event_rows(scope),'reading_count':count,'prediction':forecast(mode,row,stale),
            'firebase':{k:v for k,v in connection.items() if k!='received'},
            'telegram_configured':TG_CONFIGURED,'demo_scenario':scenario,
            'device_id':DEVICE,'capacity_kg':CAPACITY,'empty_kg':EMPTY}

def telegram_test(mode):
    global LAST_TEST
    if not TG_CONFIGURED:
        return False,'Add the Telegram bot token and chat ID in config.json and restart the app.'
    with LOCK:
        if time.monotonic()-LAST_TEST<5: return False,'Wait five seconds before sending another test.'
        LAST_TEST=time.monotonic()
    s=state(mode); row=s['reading']
    text='[TEST / DEMONSTRATION] Smart LPG Monitor\nThis is a manually requested notification, not an actual leak alarm.'
    if row:
        text+='\nSource: '+mode.upper()+(' (stale)' if s['stale'] else '')+'\nStatus: '+row['status']
        if row['remaining_gas_kg'] is not None: text+='\nRemaining: %.2f kg' % row['remaining_gas_kg']
        if row['mq2_adc'] is not None: text+='\nMQ2 raw ADC: '+str(row['mq2_adc'])
    ident='telegram:'+str(time.time_ns())
    try:
        result=request_json('https://api.telegram.org/bot'+str(CONFIG['telegram_bot_token'])+'/sendMessage',
                            {'chat_id':str(CONFIG['telegram_chat_id']),'text':text})
        if result.get('ok') is not True: raise RemoteError('Telegram rejected the message')
        add_event(scope_for(mode),ident,time.time(),'Telegram test sent','Telegram API confirmed the test message.',True)
        return True,'Telegram confirmed the test message was sent.'
    except (RemoteError,AttributeError) as exc:
        add_event(scope_for(mode),ident,time.time(),'Telegram test failed','Check bot token, chat ID and internet connection.',True)
        return False,'Telegram request failed. Check bot token, chat ID, and that you sent /start to the bot.'

def export_csv(mode):
    with db() as conn: rows=conn.execute('SELECT payload FROM readings WHERE scope=? ORDER BY ts ASC',(scope_for(mode),)).fetchall()
    buf=io.StringIO()
    columns=['source','ts','status','weight_kg','remaining_gas_kg','consumed_gas_kg','gas_percentage','mq2_adc','mq2_ready','hx711_ready','weight_valid','gas_warning','low_gas','refill_urgent','demo_test']
    writer=csv.DictWriter(buf,fieldnames=columns,extrasaction='ignore'); writer.writeheader()
    for r in rows:
        d=json.loads(r['payload'])
        # ISO UTC avoids ambiguity when opening the CSV in Excel.
        d['ts']=time.strftime('%Y-%m-%dT%H:%M:%SZ',time.gmtime(d['ts']))
        writer.writerow(d)
    return buf.getvalue().encode('utf-8-sig')

class Handler(BaseHTTPRequestHandler):
    def log_message(self, fmt, *args):
        pass
    def trusted_host(self):
        return self.headers.get('Host','') in {f'127.0.0.1:{PORT}',f'localhost:{PORT}'}
    def reply(self,status,body,ctype='application/json; charset=utf-8',extra=None):
        self.send_response(status)
        self.send_header('Content-Type',ctype)
        self.send_header('Content-Length',str(len(body)))
        self.send_header('Cache-Control','no-store')
        self.send_header('X-Content-Type-Options','nosniff')
        self.send_header('Referrer-Policy','no-referrer')
        self.send_header('Content-Security-Policy',"default-src 'self'; script-src 'self'; style-src 'self' 'unsafe-inline'; connect-src 'self'; img-src 'self' data:; frame-ancestors 'none'")
        if extra:
            for k,v in extra.items(): self.send_header(k,v)
        self.end_headers()
        self.wfile.write(body)
    def json(self,obj,status=200):
        self.reply(status,json.dumps(obj,allow_nan=False).encode('utf-8'))
    def do_GET(self):
        if not self.trusted_host(): return self.json({'error':'Localhost only'},403)
        parts=urlsplit(self.path)
        mode=parse_qs(parts.query).get('mode',['demo'])[0]
        if mode not in ('demo','live'): return self.json({'error':'Invalid mode'},400)
        try:
            if parts.path=='/api/state': return self.json(state(mode))
            if parts.path=='/api/export':
                return self.reply(200,export_csv(mode),'text/csv; charset=utf-8',{'Content-Disposition':f'attachment; filename="lpg_{mode}_readings.csv"'})
            files={'/':('index.html','text/html; charset=utf-8'),'/static/style.css':('style.css','text/css; charset=utf-8'),'/static/app.js':('app.js','application/javascript; charset=utf-8')}
            if parts.path in files:
                name,ctype=files[parts.path]
                return self.reply(200,(BASE/'static'/name).read_bytes(),ctype)
            return self.json({'error':'Not found'},404)
        except (OSError,ValueError,sqlite3.Error):
            self.json({'error':'Could not load data. Check the local database and config.'},500)
    def do_POST(self):
        if not self.trusted_host(): return self.json({'error':'Localhost only'},403)
        origin=self.headers.get('Origin')
        if origin and origin not in {f'http://127.0.0.1:{PORT}',f'http://localhost:{PORT}'}:
            return self.json({'error':'Origin rejected'},403)
        if self.headers.get('Content-Type','').split(';')[0]!='application/json':
            return self.json({'error':'JSON required'},415)
        try:
            n=int(self.headers.get('Content-Length','0'))
            if not 0<n<4096: raise ValueError()
            data=json.loads(self.rfile.read(n))
            if not isinstance(data,dict): raise ValueError()
        except (ValueError,TypeError): return self.json({'error':'Invalid request'},400)
        if self.path=='/api/demo':
            scenario=data.get('scenario')
            if scenario not in SCENARIOS: return self.json({'error':'Invalid demo scenario'},400)
            demo_tick(scenario); return self.json(state('demo'))
        if self.path=='/api/telegram':
            mode=data.get('mode')
            if mode not in ('demo','live'): return self.json({'error':'Invalid mode'},400)
            ok,message=telegram_test(mode)
            return self.json({'ok':ok,'message':message},200 if ok else 400)
        return self.json({'error':'Not found'},404)

def main():
    global PORT
    parser=argparse.ArgumentParser()
    parser.add_argument('--port',type=int,default=5000)
    args=parser.parse_args(); PORT=args.port
    init_db(); seed_demo(); demo_tick()
    server=ThreadingHTTPServer(('127.0.0.1',PORT),Handler)
    for worker in (demo_worker,firebase_worker):
        threading.Thread(target=worker,daemon=True).start()
    print('Smart LPG Monitor is running')
    print(f'Open http://127.0.0.1:{PORT} in your browser')
    print('Demo works without Wi-Fi or hardware. Ctrl+C stops the server.')
    try: server.serve_forever()
    except KeyboardInterrupt: pass
    finally: STOP.set(); server.server_close()

if __name__=='__main__': main()
