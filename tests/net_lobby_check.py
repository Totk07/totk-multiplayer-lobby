"""The public lobby (lobby/lb_main.c) between real rooms (totk-server) and the game's client, on localhost only.

    python tests/net_lobby_check.py [--keep]

Builds the lobby and the server with tools/build_server.py and the client with tests/net_client_check.py, then:

- the list: empty, then an open room and a locked one, with their players, places and lock; a room that fills up;
- joining from the list without a code, chat between two players who came that way, neither of them made the host;
  "Play now"; a password asked, refused and accepted; a kick; a room that left the list; a room behind another key;
- a dropped connection comes back through the lobby within the room's hold;
- hosting: the client starts a room, is its host, a stranger finds and joins it, and it ends after the host left;
- the lobby restarting: rooms come back to the list by themselves and the players inside stay;
- hostile connections: nonsense, a registration under someone else's key, a bad name, a wrong ticket, a room that
  never answers a knock, too many rooms, silence, the blocklist, and a guest's tag instead of an address in the room.

Each check prints ok or FAIL; the exit code is the number of failures. docs/lobby.md describes the lobby.
"""
import argparse
import re
import shutil
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'tools'))
sys.path.insert(0, str(ROOT / 'tests'))
import build_server  # noqa: E402
import net_client_check as cc  # noqa: E402
import net_server_check as sc  # noqa: E402

check, free_port, Server, Client = sc.check, sc.free_port, sc.Server, cc.Client
OFFLINE, ONLINE = cc.OFFLINE, cc.ONLINE

# online/proto/ol_lobby.h
LIST, JOIN, ROOM, ANSWER = 1, 2, 3, 4
T_ROOM, T_END, T_JOIN, T_READY, T_NO, T_NONCE, T_REGISTER, T_LISTED, T_STATE, T_OK, T_KNOCK, T_ANSWER = range(1, 13)
NO = dict(version=1, protocol=2, gone=3, silent=4, full=5, limit=6, auth=7, name=8, blocked=9)


class Lobby:
    def __init__(self, exe, port, *args):
        self.exe, self.port, self.args = exe, port, args
        self.start()

    def start(self):
        self.lines = []
        self.p = subprocess.Popen([str(self.exe), '--bind', '127.0.0.1', '--port', str(self.port), *self.args],
                                  stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, encoding='utf-8',
                                  creationflags=sc.NO_WINDOW)
        threading.Thread(target=self._read, args=(self.p,), daemon=True).start()
        if not self.line('listening on', 10):
            sys.exit('the lobby did not start:\n' + '\n'.join(self.lines))

    def _read(self, p):
        for line in p.stdout:
            self.lines.append(line.rstrip('\n'))

    def line(self, pattern, timeout=5):
        end = time.time() + timeout
        while time.time() < end:
            if any(re.search(pattern, ln) for ln in list(self.lines)):
                return True
            time.sleep(0.02)
        return False

    def stop(self):
        if self.p.poll() is None:
            self.p.terminate()
            self.p.wait(10)


class Raw:
    """A hand-made connection to the lobby."""

    def __init__(self, port, role=None, opening=None):
        self.s = socket.create_connection(('127.0.0.1', port), 5)
        self.buf = b''
        if role or opening:
            self.s.sendall(opening or b'TKLB' + bytes([1, role, 0, 0]))

    def send(self, kind, payload=b''):
        self.s.sendall(struct.pack('<HB', len(payload), kind) + payload)

    def frame(self, timeout=5):
        """(type, payload), or None when the connection ended or stayed silent."""
        self.s.settimeout(timeout)
        try:
            while len(self.buf) < 3 or len(self.buf) < 3 + struct.unpack('<H', self.buf[:2])[0]:
                got = self.s.recv(4096)
                if not got:
                    return None
                self.buf += got
        except OSError:
            return None
        n, kind = struct.unpack('<HB', self.buf[:3])
        out = self.buf[3:3 + n]
        self.buf = self.buf[3 + n:]
        return kind, out

    def refused(self, why, timeout=5):
        return self.frame(timeout) == (T_NO, bytes([NO[why]]))

    def ended(self, timeout=8):
        self.s.settimeout(timeout)
        try:
            return self.s.recv(4096) == b''
        except ConnectionError:
            return True
        except OSError:
            return False

    def close(self):
        self.s.close()


def listed(cl, pred, timeout=8):
    """The client's list once it satisfies pred; the last one otherwise."""
    end = time.time() + timeout
    while True:
        cl.cmd('rooms')
        ev = cl.expect('rooms', 15) or {'state': 0, 'rooms': [], 'status': 'no answer'}
        if pred({r['name']: r for r in ev['rooms']}) or time.time() > end:
            return {r['name']: r for r in ev['rooms']}, ev
        time.sleep(0.25)


def joined(cl, line):
    cl.cmd(line)
    return cl.event('state', 12, lambda e: e['state'] in (ONLINE, OFFLINE)) or {'state': -1, 'text': 'nothing'}


def leave(cl):
    cl.cmd('disconnect')
    cl.wait_dump(lambda d: d['state'] == OFFLINE, 5)
    cl.drain()


def room_settings(lobby, name, **more):
    return dict(dict(name=name, public=True, lobby=f'127.0.0.1:{lobby.port}', hold_seconds=6, max_per_ip=64,
                     max_pending_per_ip=16, connects_per_minute=100000, new_accounts_per_hour=1000, chat_burst=100,
                     chat_per_second=100.0), **more)


def run_rooms(exe, tmp):
    exe_srv, exe_lobby, exe_cl = exe
    lobby = Lobby(exe_lobby, free_port(), '--players-per-address', '500', '--rooms-per-address', '20')
    env = {'TOTK_NET_LOBBY': f'127.0.0.1:{lobby.port}'}
    a, b, c = (Client(exe_cl, tmp / n, env) for n in ('ann', 'bob', 'cas'))
    srv = pw = None
    try:
        rooms, ev = listed(a, lambda r: True)
        check(ev['state'] == 2 and not rooms and ev['best'] == -1, 'a lobby without rooms: an empty list, not an error')
        srv = Server(exe_srv, tmp / 'open', free_port(), room_settings(lobby, 'Lookout Landing', max_players=2))
        pw = Server(exe_srv, tmp / 'locked', free_port(), room_settings(lobby, 'Friends only', password='triforce'))
        rooms, ev = listed(a, lambda r: len(r) == 2)
        o, k = rooms.get('Lookout Landing', {}), rooms.get('Friends only', {})
        check((o.get('players'), o.get('max'), o.get('locked'), o.get('fits')) == (0, 2, 0, 1), f'the open room is listed ({o})')
        check((k.get('players'), k.get('max'), k.get('locked')) == (0, 8, 1), f'the locked room is listed as locked ({k})')
        check(ev['rooms'][ev['best']]['name'] == 'Lookout Landing', '"Play now" picks the open room, not the locked one')
        listed(b, lambda r: len(r) == 2)
        listed(c, lambda r: len(r) == 2)

        ev = joined(a, 'play Ann')
        check(ev['state'] == ONLINE, f'joining from the list with no address and no code ({ev["text"]})')
        ev = joined(b, f'join {o["key"][:12]} Bob')
        check(ev['state'] == ONLINE, f'a second player joins ({ev["text"]})')
        d = a.wait_dump(lambda d: len(d['players']) == 2) or {}
        check({p['name'] for p in d.get('players', [])} == {'Ann', 'Bob'}, 'they see each other')
        check(all(p['role'] == 0 for p in d.get('players', [])), 'nobody from the public list is made the host')
        a.drain()
        b.cmd('say all hello from the list')
        check(a.chat(5, lambda e: e['text'] == 'hello from the list') is not None, 'chat passes through the lobby')
        check(srv.wait_line(r'guest-[0-9a-f]{16}') is not None, "the room sees a guest's tag")
        rooms, ev = listed(c, lambda r: r['Lookout Landing']['players'] == 2)
        check(rooms['Lookout Landing']['players'] == 2 and ev['best'] == -1, 'the list counts them, and a full room is not picked')
        ev = joined(c, f'join {o["key"]} Cas')
        check(ev['state'] == OFFLINE and 'full' in ev['text'].lower(), f'a full room says so ({ev["text"]})')

        b.drain()
        b.cmd('drop')
        time.sleep(0.5)
        check(b.wait_dump(lambda d: d['state'] == ONLINE and len(d['players']) == 2, 10) is not None,
              'a dropped connection comes back through the lobby')
        b.drain()
        srv.cmd('kick Bob be nice')
        ev = b.event('state', 5, lambda e: e['state'] == OFFLINE)
        check(ev is not None and 'be nice' in b.dump().get('status', ''), 'a kick reaches a player who came through the lobby')

        c.drain()
        ev = joined(c, f'join {k["key"]} Cas')
        check(ev['state'] == OFFLINE, f'a locked room refuses a player without the password ({ev["text"]})')
        ev = joined(c, f'join {k["key"]} Cas wrong')
        check(ev['state'] == OFFLINE, f'and one with a wrong password ({ev["text"]})')
        ev = joined(c, f'join {k["key"]} Cas triforce')
        check(ev['state'] == ONLINE, f'the right password lets them in ({ev["text"]})')

        # The lobby restarts: who plays through it reconnects, the rooms list themselves again.
        lobby.stop()
        lobby.start()
        rooms, _ = listed(b, lambda r: len(r) == 2, 15)
        check(len(rooms) == 2, 'after a restart of the lobby the rooms are back on the list')

        for cl in (a, b, c):
            leave(cl)
        pw.cmd('public off')
        rooms, _ = listed(b, lambda r: len(r) == 1)
        check('Friends only' not in rooms, '"public off" takes the room off the list')
        b.drain()
        ev = joined(c, f'join {k["key"]} Cas')   # c's list is older and still has it
        check(ev['state'] == OFFLINE and ev['text'], f'joining a room that left: a plain message ({ev["text"]})')
        pw.cmd('public on')
        rooms, _ = listed(b, lambda r: len(r) == 2)
        check('Friends only' in rooms, '"public on" puts it back')
    finally:
        for cl in (a, b, c):
            cl.stop()
        for s in (srv, pw):
            if s:
                s.stop()
        lobby.stop()


def run_host(exe, tmp):
    """"Host a public game": the client starts totk-server from its own folder."""
    exe_srv, exe_lobby, exe_cl = exe
    lobby = Lobby(exe_lobby, free_port())
    env = {'TOTK_NET_LOBBY': f'127.0.0.1:{lobby.port}'}
    h, g = Client(exe_cl, tmp / 'hana', env), Client(exe_cl, tmp / 'gus', env)
    try:
        h.cmd("hostpublic Hana 4 Hana's_room")
        check((h.expect('hosted', 5) or {}).get('text') == '', 'hosting starts')
        ev = h.event('state', 20, lambda e: e['state'] in (ONLINE, OFFLINE)) or {'state': -1, 'text': 'nothing'}
        check(ev['state'] == ONLINE, f'the host is in their own room ({ev["text"]})')
        me = cc.named(h.dump(), 'Hana')
        check(me is not None and me['role'] == 2, 'and is its host')
        rooms, _ = listed(g, lambda r: r.get("Hana's_room", {}).get('players') == 1)   # the count follows within a second
        r = rooms.get("Hana's_room", {})
        check((r.get('players'), r.get('max'), r.get('locked')) == (1, 4, 0), f'the room is on the public list ({r})')
        ev = joined(g, 'play Gus')
        check(ev['state'] == ONLINE, f'a stranger joins it at a press ({ev["text"]})')
        check(h.wait_dump(lambda d: cc.named(d, 'Gus')['role'] == 0) is not None, 'the host sees them, as a player')
        h.stop()
        t = time.time()
        ev = g.event('state', 90, lambda e: e['state'] == OFFLINE)
        check(ev is not None and 50 < time.time() - t < 80, f'the room ends a minute after its host left ({time.time() - t:.0f} s)')
        rooms, _ = listed(g, lambda r: not r)
        check(not rooms, 'and is off the list')
    finally:
        if h.p.poll() is None:
            h.stop()
        g.stop()
        lobby.stop()


def room_payload(key, name, players=1, most=8):
    return key + struct.pack('<HBBB', 1, 0, players, most) + bytes([len(name)]) + name


def run_hostile(exe, tmp):
    exe_srv, exe_lobby, exe_cl = exe
    block = tmp / 'blocks.txt'
    block.write_text('# nothing yet\n')
    lobby = Lobby(exe_lobby, free_port(), '--blocklist', str(block), '--rooms-per-address', '2',
                  '--players-per-address', '30')
    port = lobby.port
    cl = Client(exe_cl, tmp / 'eve', {'TOTK_NET_LOBBY': f'127.0.0.1:{port}'})
    rooms = []
    try:
        r = Raw(port, opening=b'GET / HTTP/1.1\r\n\r\n')
        check(r.refused('protocol') and r.ended(), 'nonsense is refused and the connection ends')
        check(Raw(port, opening=b'TKLB\x09\x01\0\0').refused('version'), 'another version of the wire is named as such')
        r = Raw(port, JOIN)
        r.s.sendall(struct.pack('<HB', 60000, T_JOIN))
        check(r.refused('protocol'), 'an oversized frame is refused')
        r = Raw(port, JOIN)
        r.send(T_JOIN, bytes(32))
        check(r.refused('gone'), 'a room nobody listed')
        for name, what in ((b'Zelda', 'auth'), (b'a\x1b[31mb', 'name'), (b'   ', 'name'), (b'', 'name'), (b'\xff\xfe', 'name')):
            r = Raw(port, ROOM)
            kind, nonce = r.frame() or (0, b'')
            r.send(T_REGISTER, bytes(64) + room_payload(bytes(range(32)), name))
            check(kind == T_NONCE and len(nonce) == 32 and r.refused(what), f'a registration with a false signature or name {name!r}: {what}')
        r = Raw(port, ANSWER)
        r.send(T_ANSWER, bytes(16))
        check(r.ended(), 'an answer with a made-up ticket ends')
        r = Raw(port)
        t = time.time()
        check(r.ended(10) and 3 < time.time() - t < 8, 'a connection that says nothing is closed')

        for i in range(3):
            rooms.append(Server(exe_srv, tmp / f'h{i}', free_port(), room_settings(lobby, f'Room {i}')))
            time.sleep(0.5)
        got, _ = listed(cl, lambda r: len(r) == 2)
        check(len(got) == 2 and rooms[2].wait_line('lobby .*address') is not None, 'rooms per address are limited')

        # The room stops answering (frozen): who knocks hears so, and the room leaves the list after the silence.
        if sys.platform != 'win32':
            import signal
            key = got['Room 0']['key']
            rooms[0].p.send_signal(signal.SIGSTOP)
            r = Raw(port, JOIN)
            r.send(T_JOIN, bytes.fromhex(key))
            check(r.refused('silent', 9), 'a room that does not answer a knock: the player hears so')
            got, _ = listed(cl, lambda r: 'Room 0' not in r, 40)
            check('Room 0' not in got, 'a silent room leaves the list')
            rooms[0].p.send_signal(signal.SIGCONT)
        block.write_text('name room 1\n')
        got, _ = listed(cl, lambda r: 'Room 1' not in r, 5)
        check('Room 1' not in got and rooms[1].wait_line('lobby .*') is not None, 'the blocklist is read again and takes a room off')

        flood = []
        for _ in range(200):
            try:
                flood.append(socket.create_connection(('127.0.0.1', port), 2))
            except OSError:
                break
        check(lobby.p.poll() is None and lobby.line('over the limits', 35), 'a flood of connections is refused and logged')
        for s in flood:
            s.close()
        time.sleep(21)   # the address's allowance fills again at two a second
        _, ev = listed(cl, lambda r: True)
        check(ev['state'] == 2, 'and the lobby still answers')
    finally:
        cl.stop()
        for s in rooms:
            s.stop()
        lobby.stop()


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument('--keep', action='store_true', help='keep the data folders')
    a = ap.parse_args()
    tmp = Path(tempfile.mkdtemp(prefix='net_lobby_check_'))
    try:
        # One folder, as an installed game with totk-server beside it: "Host a public game" looks there.
        exe_srv, _, exe_lobby = build_server.build(tmp / 'bin', debug=True, werror=True, lobby=True)
        exe = exe_srv, exe_lobby, cc.build_client(tmp / 'bin')
        t0 = time.time()
        with ThreadPoolExecutor() as pool:   # each has a lobby, rooms and ports of its own; most of it is waiting
            for job in [pool.submit(f, exe, tmp) for f in (run_rooms, run_hostile, run_host)]:
                job.result()
        print(f'{len(sc.FAILS)} failures in {time.time() - t0:.0f} s')
        for f in sc.FAILS:
            print('  ' + f)
    finally:
        if a.keep:
            print('data folders in', tmp)
        else:
            shutil.rmtree(tmp, ignore_errors=True)
    return min(len(sc.FAILS), 100)


if __name__ == '__main__':
    sys.exit(main())
