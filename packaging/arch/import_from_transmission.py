#!/usr/bin/env python3
"""Import torrents from a Transmission config dir into transmission-lt.

Adds every torrents/*.torrent via RPC `torrent-add` (paused), then
`torrent-start`s the ones whose original .resume said paused=0.
Usage: import_from_transmission.py [--url http://127.0.0.1:9091/transmission/rpc]
                                  [--src ~/.config/transmission-daemon]
"""
import argparse
import http.client
import json
import os
import sys
import urllib.parse


def bdecode(data, pos=0):
    token = data[pos:pos + 1]
    if token == b'i':
        end = data.index(b'e', pos)
        return int(data[pos + 1:end]), end + 1
    if token == b'l':
        pos += 1
        out = []
        while data[pos:pos + 1] != b'e':
            value, pos = bdecode(data, pos)
            out.append(value)
        return out, pos + 1
    if token == b'd':
        pos += 1
        out = {}
        while data[pos:pos + 1] != b'e':
            key, pos = bdecode(data, pos)
            value, pos = bdecode(data, pos)
            out[key] = value
        return out, pos + 1
    if token.isdigit():
        colon = data.index(b':', pos)
        length = int(data[pos:colon])
        start = colon + 1
        return data[start:start + length], start + length
    raise ValueError(f'bad bencode at {pos}')


class Rpc:
    def __init__(self, url):
        parts = urllib.parse.urlparse(url)
        self.host, self.port = parts.hostname, parts.port or 80
        self.path = parts.path or '/transmission/rpc'
        self.session_id = None

    def call(self, method, arguments=None, retries=3):
        body = json.dumps({'method': method, 'arguments': arguments or {}}).encode()
        headers = {'Content-Type': 'application/json'}
        if self.session_id:
            headers['X-Transmission-Session-Id'] = self.session_id
        for _ in range(retries):
            conn = http.client.HTTPConnection(self.host, self.port, timeout=60)
            try:
                conn.request('POST', self.path, body, headers)
                resp = conn.getresponse()
                data = resp.read()
                if resp.status == 409:
                    self.session_id = resp.getheader('X-Transmission-Session-Id')
                    continue
                if resp.status != 200:
                    raise RuntimeError(f'{method}: HTTP {resp.status} {data[:200]!r}')
                return json.loads(data)['arguments']
            finally:
                conn.close()
        raise RuntimeError(f'{method}: session id handshake did not settle')


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--url', default='http://127.0.0.1:9091/transmission/rpc')
    parser.add_argument('--src', default=os.path.expanduser('~/.config/transmission-daemon'))
    args = parser.parse_args()

    torrents_dir = os.path.join(args.src, 'torrents')
    resume_dir = os.path.join(args.src, 'resume')
    files = sorted(f for f in os.listdir(torrents_dir) if f.endswith('.torrent'))
    if not files:
        print('no .torrent files in', torrents_dir)
        return 1

    rpc = Rpc(args.url)
    info = rpc.call('session-get', {'fields': ['version', 'rpc-version']})
    print('server:', info.get('version'), 'rpc-version', info.get('rpc-version'))

    start_ids = []
    for name in files:
        stem = name[:-len('.torrent')]
        paused = True
        resume_path = os.path.join(resume_dir, stem + '.resume')
        if os.path.exists(resume_path):
            try:
                with open(resume_path, 'rb') as fh:
                    state, _ = bdecode(fh.read())
                paused = bool(state.get(b'paused', 1))
            except Exception:
                pass
        result = rpc.call('torrent-add',
                          {'filename': os.path.join(torrents_dir, name), 'paused': paused})
        entry = result.get('torrent-added') or result.get('torrent-duplicate')
        if not entry:
            print('  skipped:', name, result)
            continue
        if not paused:
            start_ids.append(entry['id'])
        if len(start_ids) % 200 == 0 and start_ids:
            print(f'  added {name} (start queue {len(start_ids)})')
    print(f'imported {len(files)} files; starting {len(start_ids)} torrents')
    for chunk_start in range(0, len(start_ids), 100):
        rpc.call('torrent-start', {'ids': start_ids[chunk_start:chunk_start + 100]})
    counts = rpc.call('session-stats')
    print('session-stats:', {k: counts.get(k) for k in
                               ('activeTorrentCount', 'currentStats') if k in counts})
    return 0


if __name__ == '__main__':
    sys.exit(main())
