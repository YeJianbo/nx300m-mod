"""ARM VM benchmark for /liveview.mjpg (NV12 -> libjpeg raw_data_in).

Runs the real ARM remote backend under qemu-arm-static with Xvfb and a private
mount/net namespace.  A writer replaces the NV12 frame atomically; a client
counts multipart JPEG parts.  No camera or card is touched.
"""
import hashlib
import json
import subprocess
import sys
from pathlib import Path
from wsl_paths import wsl_path

ROOT = Path(__file__).resolve().parents[1]
OUT = ROOT / 'outputs/performance/mjpeg-vm'

WRITER = r'''import os, struct, sys, time
root=__import__('pathlib').Path(sys.argv[1])
w,h=800,480
video=struct.pack('<5I2H10I',0,1,0,0,1,w,0,w,h,0,w,0,h,0,0,0,0)
window=video+struct.pack('<7I',1,1,0,0,1,1,0)
state=struct.pack('<4I',0x434c584e,1,2,0)+window+bytes(3*92)
(root/'nx300m-lcd-state.bin').write_bytes(state)
y=bytearray(w*h)
for row in range(h):
    for col in range(w):
        y[row*w+col]=(col+row*2)&255
uv=bytearray([128])*(w*(h//2))
base=bytearray(video)+y+uv
target=root/'nx300m-lcd-video-0.yuv.tmp'
final=root/'nx300m-lcd-video-0.yuv'
for i in range(4000):
    base[64+((i*37)%h)*w+((i*53)%w)]=(i*7)&255
    target.write_bytes(base)
    os.replace(target,final)
    if i==0: open(sys.argv[2],'w').write('1')
    time.sleep(.015)
'''

OSD = r'''import json, struct, sys, time, urllib.request
url=sys.argv[1]; wanted=int(sys.argv[2]); out=sys.argv[3]
alpha_seen=set(); sizes=[]; blocks=[]; times=[]; header=None
for index in range(wanted):
    started=time.monotonic()
    request=urllib.request.Request(url,data=b'',method='POST')
    response=urllib.request.urlopen(request,timeout=30)
    body=response.read();response.close()
    times.append(time.monotonic()-started)
    if len(body)<12: raise SystemExit(3)
    current=list(struct.unpack_from('>4H',body))
    if header is None: header=current
    elif current!=header: raise SystemExit(4)
    stride=8+current[2]*current[3]*4
    count=(len(body)-12)//stride
    if len(body)!=12+count*stride or body[-4:]!=b'\xff'*4: raise SystemExit(5)
    for at in range(8,len(body)-4,stride):
        pixels=at+8
        for pixel in range(0,current[2]*current[3]*4,4):
            alpha_seen.add(body[pixels+pixel+3])
    sizes.append(len(body));blocks.append(count)
    time.sleep(.21)
json.dump({'frames':len(sizes),'width':header[0],'height':header[1],
           'block_width':header[2],'block_height':header[3],
           'blocks_per_frame':min(blocks) if blocks else 0,
           'alpha_values':sorted(alpha_seen),
           'min_bytes':min(sizes) if sizes else 0,'max_bytes':max(sizes) if sizes else 0,
           'bytes':sum(sizes),'request_s':round(sum(times),3),
           'request_ms_per_frame':round(1000*sum(times)/len(times),3) if times else 0},
          open(out,'w'))
if len(sizes)<wanted or min(blocks)<120: raise SystemExit(2)
'''

CLIENT = r'''import json, sys, time, urllib.request
url=sys.argv[1]; wanted=int(sys.argv[2]); out=sys.argv[3]
def size(jpeg):
    i=2
    while i+9<len(jpeg):
        if jpeg[i]!=255: i+=1; continue
        marker=jpeg[i+1]
        if marker in (216,217) or 208<=marker<=215: i+=2; continue
        length=(jpeg[i+2]<<8)|jpeg[i+3]
        if marker in (192,193,194,195):
            return (jpeg[i+7]<<8)|jpeg[i+8],(jpeg[i+5]<<8)|jpeg[i+6]
        i+=2+length
    return 0,0
response=urllib.request.urlopen(url,timeout=20)
buffer=b''; sizes=[]; wire=0; started=time.monotonic(); w=h=0
while len(sizes)<wanted:
    data=response.read(8192)
    if not data:
        break
    wire+=len(data);buffer+=data
    while True:
        start=buffer.find(b'\xff\xd8')
        if start<0: break
        end=buffer.find(b'\xff\xd9',start+2)
        if end<0: break
        jpeg=buffer[start:end+2]
        sizes.append(len(jpeg))
        if not w: w,h=size(jpeg)
        buffer=buffer[end+2:]
    if time.monotonic()-started>30: break
response.close()
elapsed=time.monotonic()-started
json.dump({'frames':len(sizes),'width':w,'height':h,'wire_bytes':wire,
           'jpeg_bytes':sum(sizes),
           'min_jpeg':min(sizes) if sizes else 0,'max_jpeg':max(sizes) if sizes else 0,
           'elapsed_s':round(elapsed,3)},open(out,'w'))
if len(sizes)<wanted: raise SystemExit(2)
'''


def main():
    OUT.mkdir(parents=True, exist_ok=True)
    (OUT / 'writer.py').write_text(WRITER, encoding='utf-8', newline='\n')
    (OUT / 'client.py').write_text(CLIENT, encoding='utf-8', newline='\n')
    (OUT / 'osd.py').write_text(OSD, encoding='utf-8', newline='\n')
    project = wsl_path(ROOT)
    out = wsl_path(OUT)
    script = f'''set -eu
mount --make-rprivate /
mount -t tmpfs tmpfs /tmp
mount -t tmpfs tmpfs /run
ip link set lo up
cd {project}
out={out}
rf=/opt/nx300m-lab/stock-1.15
probe=$(mktemp -d /tmp/nx-mjpeg.XXXXXX)
export DISPLAY=:113 LC_ALL=C
cp outputs/metol/remote/nx-remote-controller.arm "$probe/remote"
mkdir -p "$probe/web" "$probe/DCIM"
Xvfb :113 -screen 0 800x480x24 -nolisten tcp > "$out/xvfb.log" 2>&1 &
xpid=$!
trap 'kill "$xpid" "$service" "$writer" 2>/dev/null || :' EXIT
sleep 1
python3 "$out/writer.py" /var/run "$out/writer-ready" > "$out/writer.log" 2>&1 &
writer=$!
while [ ! -f "$out/writer-ready" ]; do sleep .05; done
"$rf/qemu-arm-static" -cpu cortex-a9 -L "$rf" "$probe/remote" --listen 127.0.0.1:8781 --web-root "$probe/web" --media-root "$probe/DCIM" > "$out/service.stdout.log" 2> "$out/service.stderr.log" &
service=$!
sleep 1
read_cpu() {{
  awk -v root="$1" '
    {{parent[$1]=$4;ticks[$1]=$14+$15}}
    END {{
      marked[root]=1
      do {{
        changed=0
        for (pid in parent) if (!marked[pid] && marked[parent[pid]]) {{marked[pid]=1;changed=1}}
      }} while (changed)
      for (pid in marked) total+=ticks[pid]
      print total+0
    }}' /proc/[0-9]*/stat
}}
fd_count() {{ ls -1 /proc/$1/fd 2>/dev/null | wc -l; }}
cpu0=$(read_cpu "$service")
fd0=$(fd_count "$service")
python3 "$out/client.py" 'http://127.0.0.1:8781/liveview.mjpg' 200 "$out/full.json"
cpu1=$(read_cpu "$service")
python3 "$out/client.py" 'http://127.0.0.1:8781/liveview.mjpg?downsample=1' 200 "$out/downsample.json"
cpu2=$(read_cpu "$service")
sleep .5
fd1=$(fd_count "$service")
python3 "$out/osd.py" 'http://127.0.0.1:8781/api/v1/osd/get' 5 "$out/osd-warmup.json"
cpu3=$(read_cpu "$service")
python3 "$out/osd.py" 'http://127.0.0.1:8781/api/v1/osd/get' 200 "$out/osd.json"
cpu4=$(read_cpu "$service")
python3 "$out/osd.py" 'http://127.0.0.1:8781/api/v1/osd/get?overlay=1' 5 "$out/osd-overlay.json"
sleep 2
fd2=$(fd_count "$service")
zombies=$(ps -o stat= --ppid "$service" 2>/dev/null | grep -c '^Z' || true)
printf '%s %s %s %s %s %s %s %s %s\\n' "$cpu0" "$cpu1" "$cpu2" "$cpu3" "$cpu4" \
  "$(getconf CLK_TCK)" "$fd0" "$fd1" "$fd2" > "$out/cpu.txt"
printf '%s\\n' "$zombies" > "$out/zombies.txt"
kill "$service" "$writer" 2>/dev/null || :
wait "$service" || :
'''
    result = subprocess.run(
        ['wsl.exe', '-u', 'root', '-e', 'unshare', '--mount', '--net', '--ipc',
         '--pid', '--fork', '--mount-proc', 'sh', '-s'],
        input=script.encode(), capture_output=True, timeout=300)
    (OUT / 'probe.stdout.log').write_bytes(result.stdout)
    (OUT / 'probe.stderr.log').write_bytes(result.stderr)
    if result.returncode:
        raise RuntimeError(f'MJPEG VM probe exit {result.returncode}: '
                           + result.stderr.decode('utf-8', 'replace')[-4000:])
    cpu = (OUT / 'cpu.txt').read_text().split()
    clk = int(cpu[5])
    full = json.loads((OUT / 'full.json').read_text())
    down = json.loads((OUT / 'downsample.json').read_text())
    legacy = json.loads((OUT / 'osd.json').read_text())
    overlay = json.loads((OUT / 'osd-overlay.json').read_text())
    for item, first, last in ((full, int(cpu[0]), int(cpu[1])),
                              (down, int(cpu[1]), int(cpu[2])),
                              (legacy, int(cpu[3]), int(cpu[4]))):
        item['cpu_s'] = (last - first) / clk
        item['cpu_ms_per_frame'] = 1000 * item['cpu_s'] / item['frames']
    legacy_frames = legacy['frames']
    legacy['bytes_per_frame'] = legacy['bytes'] / legacy_frames
    full_bytes = full['jpeg_bytes'] / full['frames']
    report = {
        'remote_sha256': hashlib.sha256((ROOT / 'outputs/metol/remote/nx-remote-controller.arm').read_bytes()).hexdigest(),
        'scope': 'private ARM qemu backend, synthetic 800x480 NV12, Xvfb; '
                 'no camera/card',
        'full': full,
        'downsample': down,
        'legacy_osd': legacy,
        'overlay_osd': overlay,
        'clk_tck': clk,
        'comparison': {
            'legacy_bytes_per_frame': legacy['bytes_per_frame'],
            'full_jpeg_bytes_per_frame': full_bytes,
            'full_bytes_ratio': full_bytes / legacy['bytes_per_frame'],
            'downsample_bytes_ratio': (down['jpeg_bytes'] / down['frames']) /
                                      legacy['bytes_per_frame'],
            'full_cpu_ratio': full['cpu_ms_per_frame'] /
                              legacy['cpu_ms_per_frame'],
            'downsample_cpu_ratio': down['cpu_ms_per_frame'] /
                                    legacy['cpu_ms_per_frame'],
        },
        'fds': {'before': int(cpu[6]), 'after_mjpeg': int(cpu[7]),
                'after_osd': int(cpu[8])},
        'zombie_children': int((OUT / 'zombies.txt').read_text()),
    }
    report['passed'] = (
        full['frames'] == 200 and down['frames'] == 200 and
        legacy['frames'] == 200 and legacy['blocks_per_frame'] == 120 and
        legacy['alpha_values'] == [255] and
        overlay['frames'] == 5 and overlay['blocks_per_frame'] == 120 and
        full['width'] == 800 and full['height'] == 480 and
        down['width'] == 400 and down['height'] == 240 and
        full['jpeg_bytes'] > 0 and down['jpeg_bytes'] > 0 and
        report['fds']['after_mjpeg'] == report['fds']['before'] and
        report['zombie_children'] == 0)
    (OUT / 'report.json').write_text(json.dumps(report, indent=2) + '\n',
                                      encoding='utf-8')
    print(json.dumps(report, indent=2))


if __name__ == '__main__':
    main()
