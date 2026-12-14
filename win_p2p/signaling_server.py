#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
win_p2p 信令服务器（Python 3 标准库，零第三方依赖）

协议与 src/net/signal_client.h 完全一致：
  POST /join   body: room\npeer\n
               resp: <n>\n<peer1>\n...
  POST /send   body: room\nfrom\nto\ntype\n<base64(data)>\n
               resp: OK
  GET  /poll?room=&peer=&since=N
               resp: <count>\n 然后每条: <seq>\n<from>\n<type>\n<base64(data)>\n
               （无消息时 hold 4 秒再返回 0 条）

Android/浏览器互通：对方只要实现这 4 个接口即可，无需引入 WebSocket。
启动：python signaling_server.py [端口，默认 8080]
"""

import base64
import sys
import threading
import time
import urllib.parse
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

HOLD_SECONDS = 4
PEER_TIMEOUT = 20

_lock = threading.Condition()
rooms = {}  # room -> {'seq': int, 'peers': {peer: {'inbox': [(seq,from,type,data)], 'last': ts}}}


def _room(name):
    return rooms.setdefault(name, {'seq': 0, 'peers': {}})


class Handler(BaseHTTPRequestHandler):
    protocol_version = 'HTTP/1.1'

    def log_message(self, fmt, *args):
        pass

    def _body(self):
        n = int(self.headers.get('Content-Length') or 0)
        return self.rfile.read(n).decode('utf-8') if n else ''

    def _reply(self, text):
        data = text.encode('utf-8')
        self.send_response(200)
        self.send_header('Content-Type', 'text/plain; charset=utf-8')
        self.send_header('Content-Length', str(len(data)))
        self.end_headers()
        self.wfile.write(data)

    def do_POST(self):
        path = urllib.parse.urlparse(self.path).path
        body = self._body()
        if path == '/join':
            self._join(body)
        elif path == '/send':
            self._send(body)
        else:
            self._reply('ERR unknown\n')

    def do_GET(self):
        u = urllib.parse.urlparse(self.path)
        if u.path == '/poll':
            self._poll(urllib.parse.parse_qs(u.query))
        else:
            self._reply('ERR unknown\n')

    def _join(self, body):
        lines = body.split('\n')
        room = lines[0].strip() if lines else ''
        peer = lines[1].strip() if len(lines) > 1 else ''
        if not room or not peer:
            self._reply('ERR\n')
            return
        with _lock:
            r = _room(room)
            now = time.time()
            for p, v in list(r['peers'].items()):
                if now - v['last'] > PEER_TIMEOUT:
                    del r['peers'][p]
            others = [p for p in r['peers'] if p != peer]
            r['peers'][peer] = {'inbox': [], 'last': now}
            _lock.notify_all()
        self._reply(str(len(others)) + '\n' + ''.join(p + '\n' for p in others))

    def _send(self, body):
        lines = body.split('\n')
        if len(lines) < 4:
            self._reply('ERR\n')
            return
        room, frm, to, typ = lines[0], lines[1], lines[2], lines[3]
        data = lines[4] if len(lines) > 4 else ''
        with _lock:
            r = rooms.get(room)
            if not r:
                self._reply('ERR no-room\n')
                return
            r['seq'] += 1
            seq = r['seq']
            for p, v in r['peers'].items():
                if (to == '*' and p != frm) or p == to:
                    v['inbox'].append((seq, frm, typ, data))
            _lock.notify_all()
        self._reply('OK\n')

    def _poll(self, q):
        room = (q.get('room') or [''])[0]
        peer = (q.get('peer') or [''])[0]
        try:
            since = int((q.get('since') or ['0'])[0])
        except ValueError:
            since = 0
        deadline = time.time() + HOLD_SECONDS
        with _lock:
            r = _room(room)
            v = r['peers'].setdefault(peer, {'inbox': [], 'last': time.time()})
            while True:
                msgs = [m for m in v['inbox'] if m[0] > since]
                if msgs:
                    break
                remain = deadline - time.time()
                if remain <= 0:
                    break
                _lock.wait(remain)
                v = r['peers'].setdefault(peer, {'inbox': [], 'last': time.time()})
            v['last'] = time.time()
            lastseq = max([m[0] for m in msgs], default=since)
            v['inbox'] = [m for m in v['inbox'] if m[0] > max(since, lastseq)]

        out = str(len(msgs)) + '\n'
        for s, f, t, d in msgs:
            out += '%d\n%s\n%s\n%s\n' % (s, f, t, d)
        self._reply(out)


def main():
    port = int(sys.argv[1]) if len(sys.argv) > 1 else 8080
    srv = ThreadingHTTPServer(('0.0.0.0', port), Handler)
    srv.daemon_threads = True
    print('win_p2p signaling server listening on 0.0.0.0:%d' % port)
    try:
        srv.serve_forever()
    except KeyboardInterrupt:
        pass


if __name__ == '__main__':
    main()