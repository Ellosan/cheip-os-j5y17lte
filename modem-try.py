"""As root on the phone: loads a test build of the modem driver the way
j5-modemd does. modem-try.py FILE.ko [parameter=value ...]"""
import subprocess, sys
src = open("/usr/libexec/j5-modemd").read()
old = '["modprobe", "j5y17-modem", "board=" + board]'
assert src.count(old) == 1
src = src.replace(old, '["insmod", %r, "board=" + board] + %r' % (sys.argv[1], sys.argv[2:]))
env = {"__name__": "modem_try"}
exec(compile(src, "j5-modemd", "exec"), env)
subprocess.run(["modprobe", "wwan"])
subprocess.run(["dmesg", "-n", "4"])
mark = len(subprocess.run(["dmesg"], capture_output=True).stdout.splitlines())
try:
    env["start"]()
    print("STARTED")
except BaseException as e:
    print("failed:", e)
finally:
    env["finished"]()
out = subprocess.run(["dmesg"], capture_output=True, text=True, errors="replace").stdout.splitlines()
keep = [l for l in out if "j5y17" in l or "  mbox " in l or "  head " in l or "  raw" in l or "wwan" in l]
print("\n".join(keep[-90:]))
