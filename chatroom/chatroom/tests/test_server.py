"""
服务器自动化测试（可选）：先 make 编译，再在 chatroom 目录下运行
    python3 tests/test_server.py
测试前请先关闭正在运行的 chat_server（会占用 UDP 9001 端口）。
"""
import socket, subprocess, time, os, sys, select, tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
SERVER = os.path.join(HERE, "..", "chat_server")

PORT = 9300
if not os.path.exists(SERVER):
    sys.exit("找不到 chat_server，请先在 chatroom 目录执行 make")
srv = subprocess.Popen([SERVER, str(PORT)], stdin=subprocess.PIPE,
                       stdout=subprocess.PIPE, stderr=subprocess.STDOUT, cwd=tempfile.mkdtemp())
time.sleep(0.4)

class C:
    def __init__(self):
        self.s = socket.create_connection(("127.0.0.1", PORT)); self.buf = b""
    def send(self, line): self.s.sendall((line + "\n").encode())
    def lines(self, wait=0.4):
        end = time.time() + wait; out = []
        while time.time() < end:
            r, _, _ = select.select([self.s], [], [], 0.05)
            if r:
                d = self.s.recv(65536)
                if not d: out.append("<EOF>"); break
                self.buf += d
        while b"\n" in self.buf:
            l, self.buf = self.buf.split(b"\n", 1); out.append(l.decode())
        return out

ok = 0; fail = 0
def check(name, cond, info=""):
    global ok, fail
    if cond: ok += 1; print("  PASS", name)
    else: fail += 1; print("  FAIL", name, info)

a, b, c = C(), C(), C()
a.send("LOGIN 毛嘉博"); la = a.lines()
check("登录成功 LOGIN_OK", la and la[0] == "LOGIN_OK 毛嘉博", la)
check("在线列表含自己", any(l == "USERS 毛嘉博" for l in la), la)
b.send("LOGIN Alice"); lb = b.lines(); la = a.lines()
check("B 登录，A 收到 JOIN 通知", any(l.startswith("JOIN ") and l.endswith(" Alice") for l in la), la)
check("A 的在线列表更新", any(l.startswith("USERS") and "Alice" in l and "毛嘉博" in l for l in la), la)
c.send("LOGIN alice"); lc = c.lines()
check("重名（不区分大小写）被拒绝", lc and lc[0].startswith("LOGIN_FAIL") and "已被占用" in lc[0], lc)
c.send("LOGIN Bob"); lc = c.lines(); a.lines(); b.lines()
check("改名后登录成功", lc and lc[0] == "LOGIN_OK Bob", lc)

a.send("MSG 大家好，这是中文消息！"); la, lb, lc = a.lines(), b.lines(), c.lines()
for who, ls in (("A", la), ("B", lb), ("C", lc)):
    check(f"群聊：{who} 收到（含时间、发送者、中文）", any(l.startswith("MSG ") and " 毛嘉博 大家好，这是中文消息！" in l and len(l.split()[1]) == 8 for l in ls), ls)

b.send("PM Bob 悄悄话 secret"); la, lb, lc = a.lines(), b.lines(), c.lines()
check("私聊：接收者 C 收到", any(l.startswith("PM ") and "Alice Bob 悄悄话 secret" in l for l in lc), lc)
check("私聊：发送者 B 收到回显", any(l.startswith("PM ") for l in lb), lb)
check("私聊：A 看不到", not any("悄悄话" in l for l in la), la)
b.send("PM 不存在的人 hi"); lb = b.lines()
check("私聊对象不存在给出提示", any(l.startswith("ERR") and "不存在" in l for l in lb), lb)

a.send("LIST"); la = a.lines()
check("LIST 查看在线成员", any(l.startswith("USERS") and all(n in l for n in ("毛嘉博", "Alice", "Bob")) for l in la), la)

# 粘包：一次 send 两条消息；半包：一条消息分两次发
a.s.sendall("MSG 第一条\nMSG 第二条\n".encode()); lb = b.lines()
check("粘包：两条都正确收到", sum(1 for l in lb if l.startswith("MSG ") and ("第一条" in l or "第二条" in l)) == 2, lb)
raw = "MSG 半包测试\n".encode(); a.s.sendall(raw[:7]); time.sleep(0.3); a.s.sendall(raw[7:]); lb = b.lines()
check("半包：拼接后正确收到", any("半包测试" in l for l in lb), lb)

# 一个客户端完全不说话也不读：其他人照常聊天
silent = C(); silent.send("LOGIN 沉默的人"); time.sleep(0.2)
a.lines(); b.lines(); c.lines()
t0 = time.time(); b.send("MSG 沉默者不影响别人"); la = a.lines()
check("沉默的客户端不影响其他人", any("沉默者不影响别人" in l for l in la) and time.time() - t0 < 1.5, la)

# 新用户能看到历史消息
d = C(); d.send("LOGIN Carol"); ld = d.lines()
check("新用户收到历史消息 HIST", any(l.startswith("HIST ") and "大家好" in l for l in ld), ld)

# 退出通知
b.send("QUIT"); la = a.lines()
check("退出：其他人收到 LEAVE 通知", any(l.startswith("LEAVE ") and l.endswith(" Alice") for l in la), la)
check("退出：在线列表更新", any(l.startswith("USERS") and "Alice" not in l for l in la), la)
c.s.close(); la = a.lines()
check("异常断开也会通知", any(l.startswith("LEAVE ") and l.endswith(" Bob") for l in la), la)

# 未登录不能发消息
e = C(); e.send("MSG hi"); le = e.lines()
check("未登录发消息被拒绝", any(l.startswith("ERR") for l in le), le)

# UDP 自动发现
u = socket.socket(socket.AF_INET, socket.SOCK_DGRAM); u.settimeout(1)
u.sendto(b"WHO_IS_CHAT_SERVER", ("127.0.0.1", 9001))
try:
    data, addr = u.recvfrom(200); check("UDP 发现：服务器回复", data.decode().startswith(f"CHAT_SERVER {PORT} "), data)
except Exception as ex: check("UDP 发现：服务器回复", False, ex)

# 控制台公告和踢人
srv.stdin.write("大家注意，五分钟后演示\n".encode()); srv.stdin.flush(); la = a.lines()
check("控制台公告 NOTICE", any(l.startswith("NOTICE ") and "五分钟后演示" in l for l in la), la)
srv.stdin.write("/kick Carol\n".encode()); srv.stdin.flush(); ld = d.lines(); la = a.lines()
check("控制台踢人", "<EOF>" in ld and any(l.endswith(" Carol") and l.startswith("LEAVE") for l in la), (ld, la))

# 多客户端压力：20 个客户端同时在线
many = [C() for _ in range(20)]
for i, m in enumerate(many): m.send(f"LOGIN user{i}")
time.sleep(0.5)
for m in many: m.lines(0.05)
a.send("MSG 群发给 20+ 人"); got = sum(1 for m in many if any("群发给 20+ 人" in l for l in m.lines(0.3)))
check("20 个客户端同时在线都能收到群聊", got == 20, got)

srv.stdin.write(b"/quit\n"); srv.stdin.flush(); time.sleep(0.3)
la = a.lines()
check("关闭服务器时通知客户端", any("服务器已关闭" in l for l in la), la)
out = srv.communicate(timeout=3)[0].decode()
print(f"\n结果：{ok} 项通过，{fail} 项失败")
