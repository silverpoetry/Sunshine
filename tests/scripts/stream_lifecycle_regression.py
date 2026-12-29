"""Exercise abandoned native handshakes and restart in a private Sunshine instance."""
import argparse, base64, datetime, hashlib, http.client, json, os
from pathlib import Path
import socket, ssl, subprocess, time, urllib.parse, uuid
import xml.etree.ElementTree as ET
from cryptography import x509
from cryptography.hazmat.primitives import hashes, serialization
from cryptography.hazmat.primitives.asymmetric import rsa
from cryptography.x509.oid import NameOID

p = argparse.ArgumentParser()
p.add_argument('exe')
p.add_argument('--label', default='regression')
p.add_argument('--native-client', required=True)
p.add_argument('--output-dir', type=Path, required=True)
p.add_argument('--max-latency', type=float, default=2.0)
p.add_argument('--startup-delay', type=float, default=0.04)
p.add_argument('--scenario', choices=['cancel', 'reconnect', 'restart', 'idle-restart', 'startup-restart', 'copied-profile'], default='cancel')
a = p.parse_args()
root = Path(os.environ['LOCALAPPDATA'])/'SunshineRegression'/('lifecycle-'+uuid.uuid4().hex)
root.mkdir(parents=True)
now = datetime.datetime.now(datetime.timezone.utc)
for role in ['server', 'client']:
    key = rsa.generate_private_key(public_exponent=65537, key_size=2048)
    name = x509.Name([x509.NameAttribute(NameOID.COMMON_NAME, 'Lifecycle test '+role)])
    cert = (x509.CertificateBuilder().subject_name(name).issuer_name(name).public_key(key.public_key())
            .serial_number(x509.random_serial_number()).not_valid_before(now-datetime.timedelta(days=1))
            .not_valid_after(now+datetime.timedelta(days=1)).sign(key, hashes.SHA256()))
    (root/(role+'.key')).write_bytes(key.private_bytes(serialization.Encoding.PEM, serialization.PrivateFormat.TraditionalOpenSSL, serialization.NoEncryption()))
    (root/(role+'.pem')).write_bytes(cert.public_bytes(serialization.Encoding.PEM))
username, password, salt = 'regression', uuid.uuid4().hex, uuid.uuid4().hex
state = {'username':username, 'password':hashlib.sha256((password+salt).encode()).digest()[::-1].hex().upper(), 'salt':salt,
         'root':{'uniqueid':str(uuid.uuid4()), 'named_devices':[{'name':'regression', 'uuid':str(uuid.uuid4()), 'cert':(root/'client.pem').read_text(), 'enabled':True}]}}
(root/'state.json').write_text(json.dumps(state))
(root/'apps.json').write_text(json.dumps({'env':{}, 'apps':[{'name':'Desktop', 'cmd':''}]}))
paths = {'file_state':'state.json','credentials_file':'state.json','file_apps':'apps.json','pkey':'server.key','cert':'server.pem','log_path':'sunshine.log'}
conf = '\n'.join(f'{k} = {(root/v).as_posix()}' for k,v in paths.items())
conf += '\nport = 19089\nbind_address = 127.0.0.1\nsunshine_name = LifecycleRegression\ndd_configuration_option = disabled\nmin_log_level = 2\nsystem_tray = disabled\n'
(root/'sunshine.conf').write_text(conf)
ctx = ssl.create_default_context(cafile=str(root/'server.pem')); ctx.check_hostname=False
ctx.load_cert_chain(str(root/'client.pem'),str(root/'client.key'))
webctx = ssl.create_default_context(cafile=str(root/'server.pem')); webctx.check_hostname=False

def request(path, port=19084, method='GET', headers=None, timeout=15):
    c = http.client.HTTPSConnection('127.0.0.1',port,context=ctx if port==19084 else webctx,timeout=timeout)
    try:
        c.request(method,path,headers=headers or {})
        r=c.getresponse(); b=r.read()
        return r.status,b
    finally: c.close()

def nv(path):
    status,body=request(path)
    assert status==200,status
    return ET.fromstring(body)

out=(root/'stdout.log').open('w'); err=(root/'stderr.log').open('w')
startup_begin=time.monotonic()
proc=subprocess.Popen([str(Path(a.exe).resolve()),str(root/'sunshine.conf')],cwd=str(Path(a.exe).resolve().parent),stdout=out,stderr=err,creationflags=subprocess.CREATE_NO_WINDOW)
result={'label':a.label,'scenario':a.scenario,'private_directory':str(root),'pid':proc.pid}
starting_client = None
try:
    for _ in range(200):
        if proc.poll() is not None: raise RuntimeError('Server exited during startup')
        try:
            info=nv('/serverinfo'); break
        except OSError: time.sleep(.1)
    else: raise RuntimeError('Server readiness timed out')
    result['startup_seconds']=round(time.monotonic()-startup_begin,3)
    if a.scenario!='idle-restart':
        appid=nv('/applist').findtext('App/ID'); key=os.urandom(16).hex()
        query=urllib.parse.urlencode({'appid':appid,'mode':'1280x720x60','rikey':key,'rikeyid':'1','corever':'1','localAudioPlayMode':'0','uniqueid':'0123456789ABCDEF'})
        launched=nv('/launch?'+query); assert launched.attrib['status_code']=='200',launched.attrib
        env=os.environ.copy(); env['SUNSHINE_TEST_ABANDON_RTSP']='1'
        harness=Path(a.native_client).resolve()
        client_args=[str(harness),'127.0.0.1',info.findtext('appversion'),launched.findtext('sessionUrl0'),key]
        if a.scenario == 'copied-profile':
            # Use two independent processes with the same certificate, ID and IP.
            # Even in that case, a different client ID cannot take over a pending launch.
            conflict = nv('/resume?' + query.replace('0123456789ABCDEF', '0000000000000001'))
            assert conflict.attrib['status_code'] == '503' and conflict.find('sessionUrl0') is None
            env.pop('SUNSHINE_TEST_ABANDON_RTSP', None)
            env['SUNSHINE_TEST_HOLD_SESSION'] = '1'
            first_log = root / 'first-client.log'
            with first_log.open('w') as stream:
                starting_client = subprocess.Popen(client_args, env=env, stdout=stream, stderr=stream)
                for _ in range(200):
                    if 'start_result=0' in first_log.read_text(errors='replace'):
                        break
                    assert starting_client.poll() is None, 'First client exited before startup'
                    time.sleep(.1)
                else:
                    raise TimeoutError('First stream did not start')
                second_key = os.urandom(16).hex()
                resumed = nv('/resume?' + query.replace(key, second_key))
                assert resumed.attrib['status_code'] == '200'
                env.pop('SUNSHINE_TEST_HOLD_SESSION')
                run = subprocess.run([*client_args[:3], resumed.findtext('sessionUrl0'), second_key],
                                     env=env, capture_output=True, text=True, timeout=20)
                assert run.returncode == 0 and 'start_result=0' in run.stdout
                assert starting_client.poll() is None, 'First stream ended during second startup'
                assert 'active sessions: 2' in (root / 'sunshine.log').read_text(errors='replace')
                assert starting_client.wait(timeout=12) == 0
                starting_client = None
                result['simultaneous_encrypted_clients'] = 2
        elif a.scenario=='startup-restart':
            starting_client=subprocess.Popen(client_args,env=env,stdout=subprocess.PIPE,stderr=subprocess.STDOUT,text=True)
            time.sleep(a.startup_delay)
            result['startup_delay_seconds']=a.startup_delay
        else:
            run=subprocess.run(client_args,env=env,capture_output=True,text=True,timeout=20)
            assert run.returncode==0 and 'abandoned_after_rtsp' in run.stdout,run.stdout
            result['native_rtsp_completed']=True
    begin=time.monotonic()
    if a.scenario in ('cancel', 'reconnect', 'copied-profile'):
        result['cancel_status']=nv('/cancel').attrib['status_code']
        result['cancel_seconds']=round(time.monotonic()-begin,3)
        if a.scenario=='reconnect':
            result['reconnects']=[]
            for attempt in range(8):
                key=os.urandom(16).hex()
                query=urllib.parse.urlencode({'appid':appid,'mode':'1280x720x60','rikey':key,'rikeyid':'1','corever':'1','localAudioPlayMode':'0','uniqueid':'0123456789ABCDEF'})
                launched=nv('/launch?'+query)
                assert launched.attrib['status_code']=='200',launched.attrib
                env=os.environ.copy()
                env.pop('SUNSHINE_TEST_ABANDON_RTSP',None)
                if attempt%2==0: env['SUNSHINE_TEST_ABANDON_RTSP']='1'
                run=subprocess.run([str(harness),'127.0.0.1',info.findtext('appversion'),launched.findtext('sessionUrl0'),key],env=env,capture_output=True,text=True,timeout=20)
                assert run.returncode==0,run.stdout
                assert ('abandoned_after_rtsp' if attempt%2==0 else 'start_result=0') in run.stdout,run.stdout
                begin=time.monotonic()
                assert nv('/cancel').attrib['status_code']=='200'
                elapsed=time.monotonic()-begin
                result['reconnects'].append({'complete_stream':bool(attempt%2),'cancel_seconds':round(elapsed,3)})
                assert elapsed<a.max_latency,result['reconnects']
                assert nv('/serverinfo').attrib['status_code']=='200'
    else:
        headers={'Authorization':'Basic '+base64.b64encode(f'{username}:{password}'.encode()).decode()}
        status,body=request('/api/csrf-token',19090,headers=headers)
        assert status==200,(status,body)
        headers['X-CSRF-Token']=json.loads(body)['csrf_token']
        begin=time.monotonic()
        try:
            result['restart_http_status'],body=request('/api/restart',19090,'POST',headers,15)
        except (OSError,http.client.HTTPException) as e:
            result['restart_http_error']=type(e).__name__
        result['exit_code']=proc.wait(timeout=18)
        result['restart_seconds']=round(time.monotonic()-begin,3)
finally:
    if proc.poll() is None: proc.terminate(); proc.wait(timeout=10)
    if starting_client is not None:
        try:
            client_output,_=starting_client.communicate(timeout=12)
        except subprocess.TimeoutExpired:
            starting_client.terminate()
            client_output,_=starting_client.communicate(timeout=5)
        (root/'startup-client.log').write_text(client_output)
        result['startup_client_exit_code']=starting_client.returncode
    out.close(); err.close()
    a.output_dir.mkdir(parents=True, exist_ok=True)
    (a.output_dir/(a.label+'-'+a.scenario+'.json')).write_text(json.dumps(result,indent=2))
    print(json.dumps(result,indent=2),flush=True)

if a.scenario in ('cancel', 'reconnect', 'copied-profile'):
    assert result['cancel_status']=='200'
    assert result['cancel_seconds'] < a.max_latency, result
else:
    assert result.get('restart_http_status')==200, result
    assert result['exit_code']==0 and result['restart_seconds'] < a.max_latency, result
