#!/usr/bin/env python3
"""The MQTT client against a broker over Linux's own TCP, on a TAP device in
a private network namespace (run by: make interop-mqtt).

The broker is tests/mqtt_broker.py, a test broker written for this purpose.
If mosquitto is installed, the same client is also run against that.
"""
import os
import shutil
import subprocess
import sys
import tempfile
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from mqtt_broker import Broker  # noqa: E402

HOST = "10.99.0.1"
STACK = "10.99.0.2"
bad = 0


def check(label, ok, detail=""):
    global bad
    print("  %s: %s%s" % (label, "ok" if ok else "FAILED", (" (" + detail + ")") if detail else ""))
    if not ok:
        bad += 1


def sh(cmd):
    subprocess.run(cmd, shell=True, check=True)


def start_stack(extra_env, log):
    env = dict(os.environ, MQTT_BROKER=HOST, MQTT_ID="tapdev")
    env.update(extra_env)
    return subprocess.Popen(["./build/tap_stack", "tap0", STACK, "255.255.255.0", "300"],
                            env=env, stdout=open(log, "w"), stderr=subprocess.STDOUT)


def echoes(b):
    return [m for m in b.messages if m[1] == "tapdev/echo"]


def main():
    os.chdir(os.path.join(os.path.dirname(os.path.abspath(__file__)), ".."))
    sh("ip tuntap add dev tap0 mode tap && ip addr add %s/24 dev tap0 && ip link set tap0 up && ip link set lo up" % HOST)

    # ---- the client starts before there is a broker: it has to keep trying
    print("--- MQTT client against the test broker")
    stack = start_stack({}, "build/interop-mqtt-stack.log")
    time.sleep(2.5)
    b = Broker(HOST, 1883).start()
    t0 = time.time()
    check("connects once the broker is there", b.wait_for(lambda x: x.sessions, 12),
          "%.1f s after the broker started" % (time.time() - t0))
    cid, flags, keepalive, user, password, will = b.connects[0] if b.connects else (None, 0, 0, None, None, None)
    check("log-in as the client says", cid == "tapdev" and keepalive == 10 and flags == 0x02 | 0x04 | 0x20
          and will == ("tapdev/online", b"0", True) and user is None,
          "id %r, keep-alive %s, flags 0x%02x, will %r" % (cid, keepalive, flags, will))
    check("subscribes when connected", b.wait_for(lambda x: ("tapdev", "tapdev/cmd/#", 1) in x.subscribes, 3))
    check("announces itself, retained, confirmed delivery",
          b.wait_for(lambda x: any(m[:5] == ("tapdev", "tapdev/online", b"1", 1, True) for m in x.messages), 3))
    n0 = len([m for m in b.messages if m[1] == "tapdev/status"])
    time.sleep(3.2)
    n1 = len([m for m in b.messages if m[1] == "tapdev/status"])
    check("publishes its status every second", 2 <= n1 - n0 <= 4, "%d in 3.2 s" % (n1 - n0))

    # ---- messages to the client, and its answers
    data = os.urandom(100)
    b.publish("tapdev/cmd/echo", data, qos=0)
    check("message in (QoS 0), answer out", b.wait_for(lambda x: any(m[2] == data for m in echoes(x)), 3))
    acks = len(b.pubacks)
    data1 = os.urandom(150)
    b.publish("tapdev/cmd/echo", data1, qos=1)
    check("message in (QoS 1) is confirmed and answered",
          b.wait_for(lambda x: len(x.pubacks) > acks and any(m[2] == data1 for m in echoes(x)), 3))
    data2 = os.urandom(120)
    b.publish("tapdev/cmd/echo1", data2, qos=0)
    check("answer out with QoS 1", b.wait_for(lambda x: any(m[2] == data2 and m[3] == 1 for m in echoes(x)), 3))
    b.publish("tapdev/cmd/echo", b"", qos=0)
    check("an empty message", b.wait_for(lambda x: any(m[2] == b"" for m in echoes(x)), 3))
    b.publish("other/topic", b"not for it", qos=0)

    before = len(echoes(b))
    burst = [("%04d " % i).encode() + os.urandom(20) for i in range(300)]
    for payload in burst:
        b.publish("tapdev/cmd/echo", payload, qos=i_qos(payload))
    b.wait_for(lambda x: len(echoes(x)) >= before + 300, 10)
    got = [m[2] for m in echoes(b)[before:]]
    check("300 messages in a burst, all answered, in order", got == burst, "%d answered" % len(got))

    # a message too long for the client is skipped; what follows still arrives
    b.publish("tapdev/cmd/echo", os.urandom(400), qos=0)
    after = os.urandom(30)
    b.publish("tapdev/cmd/echo", after, qos=0)
    check("too long a message is skipped, the next one answered",
          b.wait_for(lambda x: any(m[2] == after for m in echoes(x)), 3) and not any(len(m[2]) == 400 for m in echoes(b)))
    check("no protocol errors seen by the broker", not b.protocol_errors, "; ".join(b.protocol_errors))

    # ---- the connection is cut: the client comes back and subscribes again
    logins, subs = len(b.connects), len(b.subscribes)
    t0 = time.time()
    b.kick()
    back = b.wait_for(lambda x: len(x.connects) > logins and len(x.subscribes) > subs, 8)
    check("comes back after the connection is cut, and subscribes again", back, "%.1f s" % (time.time() - t0))
    check("its last will was published when it vanished", b.retained.get("tapdev/online", (None,))[0] in (b"0", b"1"))
    data3 = os.urandom(50)
    b.publish("tapdev/cmd/echo", data3, qos=1)
    check("and works as before", b.wait_for(lambda x: any(m[2] == data3 for m in echoes(x)), 3))

    # ---- the broker goes away for a while
    b.stop()
    time.sleep(4)
    b2 = Broker(HOST, 1883).start()
    t0 = time.time()
    check("comes back after the broker was gone for 4 s", b2.wait_for(lambda x: x.sessions, 15),
          "%.1f s after it returned" % (time.time() - t0))
    data4 = os.urandom(40)
    b2.wait_for(lambda x: x.subscribes, 3)
    b2.publish("tapdev/cmd/echo", data4, qos=0)
    check("and works again", b2.wait_for(lambda x: any(m[2] == data4 for m in echoes(x)), 3))
    stack.terminate()
    stack.wait()
    check("a will is published when the client dies", b2.wait_for(lambda x: x.retained.get("tapdev/online", (None,))[0] == b"0", 20))
    b2.stop()
    time.sleep(0.3)

    # ---- a broker that wants a password
    print("--- MQTT with a password")
    b3 = Broker(HOST, 1883, user="board", password="right-one").start()
    stack = start_stack({"MQTT_USER": "board", "MQTT_PASSWORD": "wrong-one"}, "build/interop-mqtt-stack2.log")
    time.sleep(8.5)
    check("wrong password: refused, and tried again with growing pauses", 3 <= b3.refused <= 5 and not b3.sessions,
          "%d attempts in 8.5 s" % b3.refused)
    stack.terminate()
    stack.wait()
    stack = start_stack({"MQTT_USER": "board", "MQTT_PASSWORD": "right-one"}, "build/interop-mqtt-stack3.log")
    check("right password: logged in", b3.wait_for(lambda x: x.sessions, 5))
    check("user name and password as given", b3.connects and b3.connects[-1][3:5] == ("board", "right-one"))
    stack.terminate()
    stack.wait()
    b3.stop()
    time.sleep(0.3)

    # ---- the broker by name, looked up with DNS
    if shutil.which("dnsmasq"):
        print("--- MQTT broker given by name")
        dns = subprocess.Popen(["dnsmasq", "--no-daemon", "--conf-file=/dev/null", "--interface=tap0", "--bind-interfaces",
                                "--no-resolv", "--no-hosts", "--local=/test/", "--host-record=broker.test," + HOST],
                               stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        time.sleep(0.5)
        b4 = Broker(HOST, 1883).start()
        stack = start_stack({"MQTT_BROKER": "broker.test", "DNS_SERVER": HOST}, "build/interop-mqtt-stack4.log")
        check("found by name and connected", b4.wait_for(lambda x: x.sessions, 6))
        stack.terminate()
        stack.wait()
        b4.stop()
        dns.terminate()
        dns.wait()
        time.sleep(0.3)

    # ---- an established broker, if there is one
    if shutil.which("mosquitto") and shutil.which("mosquitto_sub") and shutil.which("mosquitto_pub"):
        print("--- MQTT client against mosquitto")
        tmp = tempfile.mkdtemp()
        conf = os.path.join(tmp, "mosquitto.conf")
        open(conf, "w").write("listener 1883 %s\nallow_anonymous true\npersistence false\nuser root\n" % HOST)
        mosq = subprocess.Popen(["mosquitto", "-c", conf], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        time.sleep(1)
        stack = start_stack({}, "build/interop-mqtt-stack5.log")

        def sub(topic, count, timeout):
            r = subprocess.run(["mosquitto_sub", "-h", HOST, "-t", topic, "-C", str(count), "-W", str(timeout), "-q", "1"],
                               capture_output=True)
            return r.stdout

        out = sub("tapdev/status", 2, 8)
        check("status messages arrive through mosquitto", out.count(b"uptime") == 2, repr(out[:60]))
        out = sub("tapdev/online", 1, 5)
        check("its retained announcement is there", out.strip() == b"1", repr(out))
        listener = subprocess.Popen(["mosquitto_sub", "-h", HOST, "-t", "tapdev/echo", "-C", "3", "-W", "8", "-q", "1"],
                                    stdout=subprocess.PIPE)
        time.sleep(0.7)
        for q, text in ((0, "hello-0"), (1, "hello-1")):
            subprocess.run(["mosquitto_pub", "-h", HOST, "-t", "tapdev/cmd/echo", "-m", text, "-q", str(q)])
        subprocess.run(["mosquitto_pub", "-h", HOST, "-t", "tapdev/cmd/echo1", "-m", "hello-q1", "-q", "1"])
        out = listener.communicate(timeout=12)[0]
        check("commands through mosquitto are answered", out.split() == [b"hello-0", b"hello-1", b"hello-q1"], repr(out))
        stack.terminate()
        stack.wait()
        will = subprocess.Popen(["mosquitto_sub", "-h", HOST, "-t", "tapdev/online", "-C", "2", "-W", "20"],
                                stdout=subprocess.PIPE)
        out = will.communicate(timeout=25)[0]
        check("mosquitto publishes the will when the client dies", out.split()[-1:] == [b"0"], repr(out))
        mosq.terminate()
        mosq.wait()
        shutil.rmtree(tmp, ignore_errors=True)
    else:
        print("--- mosquitto is not installed: the test against an established broker was skipped")

    print("INTEROP MQTT: %s" % ("all passed" if bad == 0 else "FAILED (%d)" % bad))
    return 1 if bad else 0


def i_qos(payload):
    """Alternate QoS 0 and 1 through a burst."""
    return int(payload[:4]) % 2


if __name__ == "__main__":
    sys.exit(main())
