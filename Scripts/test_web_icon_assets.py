#!/usr/bin/env python3
"""Verify immutable HTTP delivery of the icons that overview snapshots refer to."""
import base64
import hashlib
import http.client
import os
from pathlib import Path
import socket
import subprocess
import sys
import tempfile
import time
sys.dont_write_bytecode = True
from test_layout_storage import request

with tempfile.TemporaryDirectory(prefix='shell-icons-') as directory:
    root = Path(directory)
    (root/'services').mkdir()
    png = base64.b64decode('iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAQAAAC1HAwCAAAAC0lEQVR42mP8/x8AAwMCAO+aVZ0AAAAASUVORK5CYII=')
    key = hashlib.sha256(png).hexdigest()
    (root/'web-icons').mkdir(mode=0o700)
    (root/'web-icons'/(key + '.png')).write_bytes(png)
    icon_url = '/api/icon?key=' + key
    if len(sys.argv) < 3:
        print('SKIP: pass outershelld and the web server to test icon delivery')
        sys.exit(0)
    api, web_path = root/'api', root/'web'
    env = dict(os.environ, OUTERSHELL_HOME=str(root))
    with (root/'log').open('wb') as log:
        daemon = subprocess.Popen([sys.argv[1], '--api-socket-path',str(api),'--service-manager','internal','--services-dir',str(root/'services'),'--stay-alive'],env=env,stdout=log,stderr=log)
        web = None
        try:
            for _ in range(100):
                try:
                    request(api,11)
                    break
                except (OSError,RuntimeError): time.sleep(.02)
            web = subprocess.Popen([sys.argv[2],'--socket-path',str(web_path),'--api-socket-path',str(api),'--web-root',str(root)],env=env,stdout=log,stderr=log)
            for _ in range(100):
                if web_path.exists():break
                time.sleep(.02)
            def fetch(url):
                c=http.client.HTTPConnection('localhost',timeout=5)
                c.sock=socket.socket(socket.AF_UNIX)
                c.sock.settimeout(5)
                c.sock.connect(str(web_path))
                c.request('GET',url)
                response=c.getresponse()
                result=response.status,dict(response.getheaders()),response.read()
                c.close()
                return result
            status,headers,body=fetch(icon_url)
            assert status==200 and body==png
            assert headers['Content-Type']=='image/png'
            assert 'immutable' in headers['Cache-Control']
            assert fetch('/api/icon?key=../../version')[0]==404
            assert fetch('/api/icon?key='+'0'*64)[0]==404
            print('PASS: immutable icon HTTP response, missing/invalid keys')
        finally:
            if web:
                web.terminate();web.wait(timeout=5)
            daemon.terminate();daemon.wait(timeout=5)
