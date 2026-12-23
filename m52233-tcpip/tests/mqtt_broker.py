#!/usr/bin/env python3
"""A small MQTT 3.1.1 broker for testing the stack's MQTT client.

It is a test tool, not a broker to rely on: one thread per client, QoS 0
and 1, wildcards, retained messages, last wills, an optional user name and
password. It was written from the MQTT 3.1.1 standard independently of the
client in stack/mqtt.c, but by the same hand, so agreement between the two
is weaker evidence than a test against an established broker.

As a program it logs what happens and publishes lines typed on its input:

    python3 tests/mqtt_broker.py --listen 192.168.50.1 [--port 1883]
                                 [--user NAME --password PASSWORD]
    then type:  topic payload

As a module, Broker(...).start() runs it in the background; see the methods.
"""
import socket
import sys
import threading
import time


def topic_matches(pattern, topic):
    """MQTT topic filter matching: + is one level, # is the rest."""
    p = pattern.split("/")
    t = topic.split("/")
    for i, level in enumerate(p):
        if level == "#":
            return i == len(p) - 1
        if i >= len(t):
            return False
        if level != "+" and level != t[i]:
            return False
    return len(p) == len(t)


class Session:
    def __init__(self, conn, addr):
        self.conn = conn
        self.addr = addr
        self.client_id = None
        self.subs = {}              # filter -> qos
        self.will = None            # (topic, payload, retain)
        self.keepalive = 0
        self.connect_flags = 0
        self.clean_goodbye = False
        self.lock = threading.Lock()
        self.last_heard = time.time()

    def send(self, data):
        with self.lock:
            try:
                self.conn.sendall(data)
            except OSError:
                pass


class Broker:
    def __init__(self, host="127.0.0.1", port=1883, user=None, password=None, verbose=False):
        self.host, self.port = host, port
        self.user, self.password = user, password
        self.verbose = verbose
        self.sessions = []
        self.retained = {}
        self.lock = threading.Lock()
        self.cond = threading.Condition(self.lock)
        self.connects = []          # (client_id, flags, keepalive, user, password, will) per log-in
        self.refused = 0
        self.messages = []          # (client_id, topic, payload, qos, retain, dup) as received
        self.subscribes = []        # (client_id, filter, qos)
        self.pings = 0
        self.pubacks = []           # packet ids confirmed by clients
        self.disconnects = 0        # connections that ended, with or without goodbye
        self.goodbyes = 0
        self.protocol_errors = []
        self.next_id = 1
        self.listener = None
        self.running = False

    # ---- control -------------------------------------------------------

    def start(self):
        self.listener = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        self.listener.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self.listener.bind((self.host, self.port))
        self.listener.listen(8)
        self.running = True
        threading.Thread(target=self._accept, daemon=True).start()
        return self

    def stop(self):
        """Stop listening and cut every client off without a word."""
        self.running = False
        # shutdown() is what wakes the thread waiting in accept(); close()
        # alone would leave the port taken until that thread returned
        try:
            self.listener.shutdown(socket.SHUT_RDWR)
        except OSError:
            pass
        try:
            self.listener.close()
        except OSError:
            pass
        with self.lock:
            sessions = list(self.sessions)
        for s in sessions:
            self.kick(s)

    def kick(self, session=None):
        """Close a client's connection (the first client's if none is given)."""
        with self.lock:
            if session is None:
                session = self.sessions[0] if self.sessions else None
        if session:
            try:
                session.conn.shutdown(socket.SHUT_RDWR)
            except OSError:
                pass
            session.conn.close()

    def publish(self, topic, payload, qos=0, retain=False):
        """Publish as if a client had sent it."""
        if isinstance(payload, str):
            payload = payload.encode()
        self._route(None, topic, payload, qos, retain)

    def wait_for(self, predicate, timeout=10.0):
        """Wait until predicate(broker) is true. Returns whether it became true."""
        deadline = time.time() + timeout
        with self.cond:
            while not predicate(self):
                left = deadline - time.time()
                if left <= 0:
                    return False
                self.cond.wait(left)
            return True

    def log(self, text):
        if self.verbose:
            print(text, flush=True)

    # ---- internals -----------------------------------------------------

    def _note(self):
        with self.cond:
            self.cond.notify_all()

    def _accept(self):
        while self.running:
            try:
                conn, addr = self.listener.accept()
            except OSError:
                return
            conn.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
            threading.Thread(target=self._serve, args=(Session(conn, addr),), daemon=True).start()

    @staticmethod
    def _read_exact(conn, n):
        data = b""
        while len(data) < n:
            chunk = conn.recv(n - len(data))
            if not chunk:
                raise ConnectionError("closed")
            data += chunk
        return data

    def _read_packet(self, s):
        first = self._read_exact(s.conn, 1)[0]
        length, shift = 0, 0
        for _ in range(4):
            b = self._read_exact(s.conn, 1)[0]
            length |= (b & 0x7F) << shift
            shift += 7
            if not b & 0x80:
                break
        else:
            raise ValueError("length field longer than four bytes")
        return first, self._read_exact(s.conn, length) if length else b""

    @staticmethod
    def _text(body, at):
        n = (body[at] << 8) | body[at + 1]
        if at + 2 + n > len(body):
            raise ValueError("string runs past the packet")
        return body[at + 2:at + 2 + n], at + 2 + n

    @staticmethod
    def _packet(first, body):
        length = len(body)
        out = bytearray([first])
        while True:
            b = length & 0x7F
            length >>= 7
            out.append(b | (0x80 if length else 0))
            if not length:
                break
        return bytes(out) + body

    def _serve(self, s):
        try:
            s.conn.settimeout(15)
            first, body = self._read_packet(s)
            if first != 0x10:
                raise ValueError("first packet is not CONNECT (0x%02x)" % first)
            name, at = self._text(body, 0)
            level, flags = body[at], body[at + 1]
            s.keepalive = (body[at + 2] << 8) | body[at + 3]
            at += 4
            if name != b"MQTT" or level != 4:
                raise ValueError("not MQTT 3.1.1: %r level %d" % (name, level))
            if flags & 0x01:
                raise ValueError("reserved connect flag set")
            client_id, at = self._text(body, at)
            will = None
            if flags & 0x04:
                wt, at = self._text(body, at)
                wm, at = self._text(body, at)
                will = (wt.decode(), wm, bool(flags & 0x20))
            user = password = None
            if flags & 0x80:
                user, at = self._text(body, at)
                user = user.decode()
            if flags & 0x40:
                password, at = self._text(body, at)
                password = password.decode()
            if at != len(body):
                raise ValueError("CONNECT has %d bytes too many" % (len(body) - at))
            s.client_id = client_id.decode()
            s.connect_flags = flags
            s.will = will

            if self.password is not None and (user != self.user or password != self.password):
                with self.lock:
                    self.refused += 1
                    self.connects.append((s.client_id, flags, s.keepalive, user, password, will))
                self.log("REFUSED %s (user %r)" % (s.client_id, user))
                self._note()
                s.send(bytes([0x20, 2, 0, 4 if user is None or password is None else 5]))
                return
            with self.lock:
                # a second connection under the same client id replaces the first
                for old in [x for x in self.sessions if x.client_id == s.client_id]:
                    old.clean_goodbye = True
                    try:
                        old.conn.close()
                    except OSError:
                        pass
                self.sessions.append(s)
                self.connects.append((s.client_id, flags, s.keepalive, user, password, will))
            self.log("CONNECT %s keepalive %d from %s" % (s.client_id, s.keepalive, s.addr[0]))
            s.send(bytes([0x20, 2, 0, 0]))
            self._note()

            s.conn.settimeout(s.keepalive * 1.5 if s.keepalive else None)
            while True:
                first, body = self._read_packet(s)
                kind = first & 0xF0
                if kind == 0x30:
                    qos = (first >> 1) & 3
                    if qos > 1:
                        raise ValueError("QoS %d not supported by this test broker" % qos)
                    topic, at = self._text(body, 0)
                    pid = 0
                    if qos:
                        pid = (body[at] << 8) | body[at + 1]
                        at += 2
                    payload = body[at:]
                    topic = topic.decode()
                    if "+" in topic or "#" in topic or not topic:
                        raise ValueError("bad topic to publish on: %r" % topic)
                    with self.lock:
                        self.messages.append((s.client_id, topic, payload, qos, bool(first & 1), bool(first & 8)))
                    self.log("PUBLISH %s %s %r qos %d%s%s" % (s.client_id, topic, payload[:60], qos,
                                                                " retain" if first & 1 else "", " dup" if first & 8 else ""))
                    if qos:
                        s.send(bytes([0x40, 2, pid >> 8, pid & 255]))
                    self._route(s, topic, payload, qos, bool(first & 1))
                elif kind == 0x40:
                    with self.lock:
                        self.pubacks.append((body[0] << 8) | body[1])
                elif kind == 0x80:
                    if first != 0x82:
                        raise ValueError("SUBSCRIBE with wrong flags 0x%02x" % first)
                    pid = (body[0] << 8) | body[1]
                    at, granted = 2, []
                    while at < len(body):
                        flt, at = self._text(body, at)
                        qos = body[at]
                        at += 1
                        if qos > 2:
                            raise ValueError("requested QoS %d" % qos)
                        flt = flt.decode()
                        s.subs[flt] = min(qos, 1)
                        granted.append(min(qos, 1))
                        with self.lock:
                            self.subscribes.append((s.client_id, flt, qos))
                        self.log("SUBSCRIBE %s %s qos %d" % (s.client_id, flt, qos))
                    if not granted:
                        raise ValueError("SUBSCRIBE without a topic")
                    s.send(self._packet(0x90, bytes([pid >> 8, pid & 255] + granted)))
                    for topic, (payload, rqos) in list(self.retained.items()):
                        for flt, sqos in s.subs.items():
                            if topic_matches(flt, topic):
                                self._deliver(s, topic, payload, min(rqos, sqos), True)
                                break
                elif kind == 0xA0:
                    if first != 0xA2:
                        raise ValueError("UNSUBSCRIBE with wrong flags 0x%02x" % first)
                    pid = (body[0] << 8) | body[1]
                    at = 2
                    while at < len(body):
                        flt, at = self._text(body, at)
                        s.subs.pop(flt.decode(), None)
                    s.send(bytes([0xB0, 2, pid >> 8, pid & 255]))
                elif kind == 0xC0:
                    with self.lock:
                        self.pings += 1
                    s.send(bytes([0xD0, 0]))
                elif kind == 0xE0:
                    s.clean_goodbye = True
                    with self.lock:
                        self.goodbyes += 1
                    self.log("DISCONNECT %s" % s.client_id)
                    return
                else:
                    raise ValueError("unexpected packet 0x%02x" % first)
                self._note()
        except (ValueError, IndexError, UnicodeDecodeError) as e:
            with self.lock:
                self.protocol_errors.append("%s: %s" % (s.client_id, e))
            self.log("PROTOCOL ERROR %s: %s" % (s.client_id, e))
        except (ConnectionError, OSError, socket.timeout):
            pass
        finally:
            try:
                s.conn.close()
            except OSError:
                pass
            with self.lock:
                known = s in self.sessions
                if known:
                    self.sessions.remove(s)
                    self.disconnects += 1
            if known:
                self.log("GONE %s%s" % (s.client_id, "" if s.clean_goodbye else " (without goodbye)"))
                if s.will and not s.clean_goodbye and self.running:
                    self._route(None, s.will[0], s.will[1], 0, s.will[2])
            self._note()

    def _deliver(self, s, topic, payload, qos, retain=False):
        t = topic.encode()
        body = bytes([len(t) >> 8, len(t) & 255]) + t
        if qos:
            with self.lock:
                pid = self.next_id
                self.next_id = self.next_id % 65535 + 1
            body += bytes([pid >> 8, pid & 255])
        s.send(self._packet(0x30 | (qos << 1) | (1 if retain else 0), body + payload))

    def _route(self, sender, topic, payload, qos, retain):
        if retain:
            if payload:
                self.retained[topic] = (payload, qos)
            else:
                self.retained.pop(topic, None)
        with self.lock:
            sessions = list(self.sessions)
        for s in sessions:
            for flt, sqos in list(s.subs.items()):
                if topic_matches(flt, topic):
                    self._deliver(s, topic, payload, min(qos, sqos))
                    break


def main():
    args = sys.argv[1:]

    def opt(name, default=None):
        return args[args.index(name) + 1] if name in args else default

    broker = Broker(opt("--listen", "127.0.0.1"), int(opt("--port", "1883")),
                    opt("--user"), opt("--password"), verbose=True).start()
    print("test broker on %s:%d%s; type 'topic payload' to publish, Ctrl+D to stop"
          % (broker.host, broker.port, ", password required" if broker.password else ""), flush=True)
    try:
        for line in sys.stdin:
            parts = line.rstrip("\n").split(" ", 1)
            if parts[0]:
                broker.publish(parts[0], parts[1] if len(parts) > 1 else "")
    except KeyboardInterrupt:
        pass
    broker.stop()


if __name__ == "__main__":
    main()
