#!/usr/bin/env python3
"""
End-to-end tests for remote mounting. No network or SSH server is needed: "ssh"
is replaced by a script which runs the command against a second, private tmux
server, and killing that script is a dropped connection.

usage: remote-mount.py [case]

TEST_TMUX is the tmux to test; REMOTE_TMUX is the one to use as the remote,
which should be an unmodified tmux.
"""
import fcntl, os, pty, select, shutil, signal, struct, subprocess, sys
import tempfile, termios, time

HERE = os.path.dirname(os.path.abspath(__file__))
TEST = os.path.abspath(os.environ.get('TEST_TMUX', HERE + '/../tmux'))
REMOTE = os.path.abspath(os.environ.get('REMOTE_TMUX') or shutil.which('tmux') or TEST)

APP = r"""
import os, sys, time, tty
tty.setraw(0)
os.write(1, b'\x1b[2J\x1b[H\x1b[?1004hAPP READY\r\n> ')
time.sleep(4)
os.write(1, b'\x1b[?2026$p\x1b[c\x1b[>0q\x1b[c')
while os.read(0, 1024):
    pass
"""

# a full-screen program which only draws when its size changes, like vim
WINCH = r"""
import os, signal, time
def draw(*a):
    x, y = os.get_terminal_size(1)
    os.write(1, b'\x1b[?1049h\x1b[2J' + b''.join(b'\x1b[%d;1H%s' % (i + 1, ((b'%dx%d:' % (x, y)) * x)[:x]) for i in range(y)))
signal.signal(signal.SIGWINCH, draw)
draw()
while True: time.sleep(1)
"""

class E:
    def __init__(s,tag,b,**env):
        s.b=b; s.d=d=tempfile.mkdtemp(prefix="rm-",dir="/tmp"); os.makedirs(d+"/r"); os.makedirs(d+"/bin"); os.makedirs(d+"/pids"); os.symlink(REMOTE,d+"/r/tmux"); os.symlink(TEST,d+"/bin/tmux"); open(d+"/app.py","w").write(APP); open(d+"/winch.py","w").write(WINCH)
        open(d+"/bin/ssh","w").write(f"""#!{sys.executable}
import sys,os,subprocess,threading
a=sys.argv[1:]
while a and a[0]=='-o': a=a[2:]
if a and a[0]=='-O': sys.exit(0)
open('{d}/pids/%d'%os.getpid(),'w')
e=dict(os.environ); e.pop('TMUX',None); e.pop('TMUX_PANE',None); e['TMUX_TMPDIR']='{d}/r'; e['PATH']='{d}/r:/usr/bin:/bin'
p=subprocess.Popen(['/bin/sh','-c',' '.join(a[1:])],stdin=subprocess.PIPE,stdout=subprocess.PIPE,env=e)
def up():
    while True:
        x=os.read(0,65536)
        if not x: p.stdin.close(); return
        p.stdin.write(x); p.stdin.flush()
threading.Thread(target=up,daemon=True).start()
while True:
    x=os.read(p.stdout.fileno(),65536)
    if not x: break
    os.write(1,x)
os._exit(p.wait())
"""); os.chmod(d+"/bin/ssh",0o755)
        base={k:v for k,v in os.environ.items() if k not in('TMUX','TMUX_PANE')}
        s.le=dict(base,PATH=d+"/bin:/usr/bin:/bin:/usr/sbin:/sbin",TERM="xterm-256color",**env); s.re=dict(base,TMUX_TMPDIR=d+"/r")
        s.fd=None
    def run(s,c,e):
        r=subprocess.run(c,env=e,capture_output=True,text=True,timeout=15); return (r.stdout+r.stderr).rstrip()
    def L(s,*a): return s.run([s.b,'-S',s.d+'/l.sock','-f','/dev/null',*a],s.le)
    def R(s,*a): return s.run([REMOTE,'-f','/dev/null',*a],s.re)
    def rnew(s,cmd,*o): s.R('new-session','-d','-s','0','-x','80','-y','24',*o,cmd)
    def up(s): s.L('new-session','-d','-s','base','-x','80','-y','24'); s.L('remote-add','h'); s.mounted()
    def mounted(s):
        # wait until every remote session is mounted and streaming
        end=time.time()+12
        while time.time()<end:
            n=len(s.R('ls','-F','x').split()); m=sum(x.startswith('h/') for x in s.L('ls','-F','#S').split('\n')); c=len(s.R('list-clients','-F','x').split())
            if m>=n and c>=n: break
            time.sleep(.2)
        s.wait(.7)
    def attach(s,t):
        pid,s.fd=pty.fork()
        if pid==0: os.execve(s.b,[s.b,'-S',s.d+'/l.sock','attach','-t',t],s.le)
        fcntl.ioctl(s.fd,termios.TIOCSWINSZ,struct.pack('HHHH',40,120,0,0)); s.wait(1); os.kill(pid,signal.SIGWINCH); s.wait(1)
    def wait(s,t):
        e=time.time()+t
        while time.time()<e:
            if s.fd is None: time.sleep(.1); continue
            if select.select([s.fd],[],[],.1)[0]:
                try: os.read(s.fd,65536)
                except OSError: s.fd=None
    def drop(s):
        n=0
        for p in os.listdir(s.d+"/pids"):
            try: os.kill(int(p),9); n+=1
            except ProcessLookupError: pass
            os.unlink(s.d+"/pids/"+p)
        return n
    def down(s): s.L('kill-server'); s.R('kill-server'); shutil.rmtree(s.d,ignore_errors=True)
    lc=lambda s,n=5: '\n'.join('    '+x for x in s.L('capture-pane','-p','-t','=h/0:').split('\n')[:n])
    rc=lambda s,n=5: '\n'.join('    '+x for x in s.R('capture-pane','-p','-t','=0:').split('\n')[:n])

CASES = 'query keys paste seed names refresh sync split many drop flap onedrop gone auth remove kill killall empty syncpanes zoom'.split()

if len(sys.argv) == 1:
    # each case has its own servers so they can run together
    ps = [subprocess.Popen([sys.executable, os.path.abspath(__file__), c], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True) for c in CASES]
    bad = 0
    for p in ps:
        out = p.communicate()[0]
        if p.returncode != 0:
            bad += 1
            print(out)
    print(f'{len(CASES) - bad} of {len(CASES)} cases passed')
    sys.exit(bad != 0)

k=sys.argv[1]; e=E(k,TEST)
fails=[]
def ck(n,ok,info=''):
    if not ok: fails.append(n)
    print(('PASS ' if ok else 'FAIL ')+k+': '+n+('' if ok else '   '+repr(info)))
def until(f,t=6):
    end=time.time()+t
    while time.time()<end:
        if f(): return True
        e.wait(.15)
    return False
scr=lambda t='=h/0:':e.L('capture-pane','-p','-t',t); rs=lambda t='=0:':e.R('capture-pane','-p','-t',t)
LS=lambda:e.L('ls','-F','#S').split('\n'); lw=lambda:e.L('list-windows','-t','=h/0','-F','#W').split('\n'); rw=lambda:e.R('list-windows','-t','0','-F','#W').split('\n')
geo='#{pane_width}x#{pane_height}@#{pane_left},#{pane_top}'
same=lambda t='':e.L('list-panes','-t','=h/0:'+t,'-F',geo)==e.R('list-panes','-t','=0:'+t,'-F',geo)
try:
    if k=='query':
        e.rnew(f"{sys.executable} {e.d}/app.py"); e.up(); e.wait(4)
        ck('no stray text','2026' not in scr() and '^[' not in scr(),scr()); ck('mirror equals remote',scr()==rs())
    if k=='keys':
        e.rnew('stty raw -echo; cat -v'); e.up(); e.attach('=h/0')
        for s in ('a','\x1ba','\x1b;','\x1b"',"\x1b'",'\x1b#','\x1b{','\x1b$','\x1b~','\x1b\\','\x1c','\x01',';','"','é','\x1b[1;5C','\x7f','\r'):
            b=rs().rstrip('\n'); e.R('send-keys','-t','=0:','-R'); e.R('clear-history','-t','=0:'); os.write(e.fd,s.encode()); e.wait(.35)
            want=''.join('^'+chr(ord(c)^64) if ord(c)<32 or ord(c)==127 else c for c in s); got=rs().strip()
            if s=='é': want=got if got in('é','M-CM-)') else 'é'
            ck('key '+repr(s),got==want,(got,want)) if s!='\r' else ck('key enter',got in('^M',''),got)
    if k=='paste':
        e.rnew("printf '\\033[?2004h'; stty raw -echo; cat -v"); e.up(); e.attach('=h/0')
        e.L('set-buffer',"it's $HOME; \"q\"\nline2"); e.L('paste-buffer','-p','-t','=h/0:'); until(lambda:'line2' in rs())
        ck('prefix ] paste',"^[[200~it's $HOME; \"q\"^Mline2^[[201~" in rs(),rs())
        os.write(e.fd,b"\x1b[200~term'paste\x1b[201~"); until(lambda:'term' in rs()); ck('terminal paste',"^[[200~term'paste^[[201~" in rs().replace('\n',''),rs())
    if k=='seed':
        e.rnew("i=0; while [ $i -lt 60 ]; do echo h$i; i=$((i+1)); done; cat <<'X'\none\n% ls\n%end 1 2 3\n%foo\nX\nsleep 99"); e.up(); e.wait(1)
        ck('screen identical with % lines',scr()==rs(),(scr(),rs())); h=e.L('capture-pane','-p','-S','-','-t','=h/0:').split('\n'); H=e.R('capture-pane','-p','-S','-','-t','=0:').split('\n'); ck('scrollback identical',h==H,(len(h),len(H),h[:3],H[:3]))
        e.R('new-window','-t','0:',"seq 50; printf '\\033[?1049h\\033[HALTSCREEN\\033[?25l'; sleep 4; printf '\\033[?1049l'; echo back; sleep 99"); until(lambda:'ALT' in e.L('capture-pane','-p','-t','=h/0:1'))
        f='#{alternate_on} #{cursor_flag} #{cursor_x},#{cursor_y}'; ck('alternate screen state',e.L('display','-p','-t','=h/0:1',f)==e.R('display','-p','-t','=0:1',f),e.L('display','-p','-t','=h/0:1',f)); e.wait(4.5)
        ck('leaving alternate screen',e.L('capture-pane','-p','-t','=h/0:1')==e.R('capture-pane','-p','-t','=0:1'),(e.L('capture-pane','-p','-t','=h/0:1'),e.R('capture-pane','-p','-t','=0:1')))
    if k=='names':
        e.rnew('sleep 99','-n','one'); e.R('new-window','-t','0:','-n',"it's",'sleep 99'); e.R('new-window','-t','0:','sleep 99'); e.R('rename-window','-t','0:2',f"x' ; run-shell 'touch {e.d}/PWN1' ; send-keys -t base: '")
        e.R('new-session','-d','-s',f'a$(touch {e.d}/PWN2)','sleep 99'); e.R('new-session','-d','-s','my sess',"echo SPACEY; sleep 99"); e.R('new-session','-d','-s',"q'uote","sleep 99"); e.up(); e.wait(2)
        ck('nothing executed locally',not [f for f in os.listdir(e.d) if f.startswith('PWN')],os.listdir(e.d)); ck('window names',lw()==rw(),(lw(),rw())); ck('session with space',"SPACEY" in scr('=h/my sess:'),LS())
        ck('all sessions mounted',len([s for s in LS() if s.startswith('h/')])==4,LS()); ck('one stream each',len(set(e.R('list-clients','-F','#{client_session}').split('\n')))==4)
    if k=='refresh':
        e.rnew('cat'); e.up(); e.attach('=h/0'); e.L('copy-mode','-t','=base:')
        i=e.L('display','-p','-t','=h/0:','#{session_id}#{window_id}#{pane_id}')
        for n in range(5): e.L('send-keys','-t','=h/0:','a','b','c',';','remote-refresh','h',';','send-keys','-t','=h/0:','d')
        e.wait(2); ck('sessions kept','h/0' in LS(),LS()); ck('same ids',i==e.L('display','-p','-t','=h/0:','#{session_id}#{window_id}#{pane_id}')); ck('client not moved',e.L('list-clients','-F','#S')=='h/0'); ck('keys all arrived',rs().split('\n')[0]=='abcd'*5,rs())
    if k=='sync':
        e.rnew('cat'); e.up(); e.R('new-window','-t','0:','-n','added','echo NEWWIN; cat'); ck('remote window appears',until(lambda:lw()==rw()),(lw(),rw()))
        ck('its content',until(lambda:'NEWWIN' in scr('=h/0:added')),scr('=h/0:added')); e.R('rename-window','-t','0:0','renamed'); ck('window rename',until(lambda:'renamed' in lw()),lw())
        e.R('new-session','-d','-s','other','echo OTHER; cat'); ck('remote session appears',until(lambda:'h/other' in LS()),LS()); ck('its content',until(lambda:'OTHER' in scr('=h/other:')),scr('=h/other:')); e.R('rename-session','-t','other','moved'); ck('session rename',until(lambda:'h/moved' in LS()),LS())
        e.R('kill-window','-t','0:added'); ck('window close',until(lambda:lw()==rw()),lw()); e.R('kill-session','-t','moved'); ck('session close',until(lambda:'h/moved' not in LS()),LS()); ck('others unaffected','h/0' in LS())
        e.R('link-window','-s','0:0','-t','0:5'); e.R('new-session','-d','-s','two','cat'); e.R('link-window','-s','0:0','-t','two:7'); e.wait(1.5); e.R('send-keys','-t','=0:0','LINKED','Enter'); e.wait(.8); ck('linked window not doubled',scr('=h/0:renamed')==rs('=0:0'),(scr('=h/0:renamed'),rs('=0:0')))
    if k=='split':
        e.rnew('echo P0; cat'); e.up(); e.attach('=h/0'); ck('size synced',until(lambda:e.R('display','-p','-t','=0:','#{window_width}x#{window_height}')=='120x39'),e.R('display','-p','-t','=0:','#{window_width}x#{window_height}'))
        e.L('split-window','-h','-t','=h/0:','-l','30'); ck('split -l 30 same geometry',until(lambda:same() and '30x' in e.L('list-panes','-t','=h/0:','-F',geo)),(e.L('list-panes','-t','=h/0:','-F',geo),e.R('list-panes','-t','=0:','-F',geo)))
        e.L('split-window','-v','-b','-t','=h/0:.0'); ck('split before',until(same) and len(e.R('list-panes','-t','=0:').split('\n'))==3)
        e.R('split-window','-h','-t','=0:.1',"echo REMSPLIT; cat"); ck('remote split of a middle pane',until(same))
        e.wait(.7); n=len(e.R('list-panes','-t','=0:').split('\n')); ck('every pane shows its own content',all(scr(f'=h/0:.{i}')==rs(f'=0:.{i}') for i in range(n)) and n==4,[(scr(f'=h/0:.{i}')[:20],rs(f'=0:.{i}')[:20]) for i in range(n)])
        for i in range(n): e.L('send-keys','-t',f'=h/0:.{i}',f'to{i}')
        e.wait(.7); ck('keys reach the right pane',all(f'to{i}' in rs(f'=0:.{i}') for i in range(n)))
        e.L('resize-pane','-Z','-t','=h/0:.0'); e.L('remote-refresh','h'); e.wait(1); ck('refresh keeps zoom',e.L('display','-p','-t','=h/0:','#{window_zoomed_flag}')=='1'); e.L('resize-pane','-Z','-t','=h/0:.0')
        e.R('kill-pane','-t','=0:.2'); ck('remote pane close',until(same)); e.L('new-window','-t','=h/0:'); ck('new window',until(lambda:len(rw())==2 and len(lw())==2 and scr('=h/0:1').strip()!=''),(lw(),rw())); e.wait(1); ck('no duplicate window',len(lw())==2,lw())
        e.L('send-keys','-t','=h/0:1','echo NW$((1+1))','Enter'); ck('new window is live',until(lambda:'NW2' in scr('=h/0:1')),scr('=h/0:1')); e.L('send-keys','-t','=h/0:1','C-d'); ck('ctrl-d closes it',until(lambda:len(lw())==1),lw())
    if k=='many':
        e.R('new-session','-d','-s','0','-x','200','-y','60','cat')
        for i in range(11): e.R('split-window','-t','0:',f'echo pane{i}; cat'); e.R('select-layout','-t','0:','tiled')
        e.up(); e.wait(1); ck('12 panes mount with geometry',same(),(e.L('list-panes','-t','=h/0:','-F',geo),e.R('list-panes','-t','=0:','-F',geo))); ck('contents',all(scr(f'=h/0:.{i}')==rs(f'=0:.{i}') for i in range(12)))
    if k in('drop','flap'):
        e.rnew('echo hello; cat'); e.R('split-window','-t','0:','echo second; cat'); e.R('new-session','-d','-s','b','cat'); e.up(); e.attach('=h/0')
        i=e.L('display','-p','-t','=h/0:','#{session_id}#{window_id}#{pane_id}')
        for r in range(1 if k=='drop' else 4):
            if k=='drop': os.rename(e.d+'/bin/ssh',e.d+'/bin/ssh.ok'); open(e.d+'/bin/ssh','w').write('#!/bin/sh\necho "ssh: connect to host h port 22: Network is unreachable" >&2\nexit 255\n'); os.chmod(e.d+'/bin/ssh',0o755)
            e.drop()
            if k=='drop':
                ck('shown as reconnecting',until(lambda:'reconnecting' in e.L('remote-list')),e.L('remote-list')); e.wait(2); ck('status line red','red' in e.L('show','-v','-t','=h/0:','status-style')); ck('client stays put',e.L('list-clients','-F','#S')=='h/0'); print('   ',e.L('remote-list'))
                e.L('send-keys','-t','=h/0:','x'); ck('new window refused offline','not connected' in e.L('new-window','-t','=h/0:'))
                e.R('send-keys','-t','=0:.0','while-away','Enter'); e.R('new-window','-t','0:','-n','offline','cat'); os.rename(e.d+'/bin/ssh.ok',e.d+'/bin/ssh')
            ok=until(lambda:'ready' in e.L('remote-list'),14); ck('reconnects by itself',ok,e.L('remote-list')); e.wait(1.5)
        ck('same session, window, pane',i==e.L('display','-p','-t','=h/0:','#{session_id}#{window_id}#{pane_id}')); ck('client still there',e.L('list-clients','-F','#S')=='h/0',e.L('list-clients','-F','#S')); ck('content caught up',scr('=h/0:.0' if k!='drop' else '=h/0:.0')==rs('=0:.0') or k=='drop' and 'while-away' in e.L('capture-pane','-p','-t','=h/0:0.0'),scr())
        ck('windows caught up',lw()==rw(),(lw(),rw())); ck('status normal again','red' not in e.L('show','-v','-t','=h/0:','status-style')); e.L('send-keys','-t','=h/0:','typed'); ck('typing works',until(lambda:'typed' in rs('=0:')) or 'typed' in e.R('capture-pane','-p','-t','=0:0.0')+e.R('capture-pane','-p','-t','=0:0.1')); ck('one stream per session',sorted(e.R('list-clients','-F','#{client_session}').split('\n'))==['0','b'],e.R('list-clients','-F','#{client_session}')); ck('no spare remote sessions',e.R('ls','-F','#S').split('\n')==['0','b'])
        ck('size restored',e.R('display','-p','-t','=0:','#{window_width}x#{window_height}')=='120x39',e.R('display','-p','-t','=0:','#{window_width}x#{window_height}'))
    if k=='onedrop':
        e.rnew('cat'); e.R('new-session','-d','-s','b','cat'); e.up(); 
        p=[x.split() for x in e.R('list-clients','-F','#{client_session} #{client_pid}').split('\n')]
        for s in ('b','0'):
            pid=dict([x.split() for x in e.R('list-clients','-F','#{client_session} #{client_pid}').split('\n')])[s]; os.kill(int(pid),9); ck(f'stream {s} comes back',until(lambda:len(e.R('list-clients').split('\n'))==2,8),e.R('list-clients')); e.wait(.8)
            e.R('send-keys','-t',f'={s}:','again'+s,'Enter'); ck(f'{s} is live',until(lambda:'again'+s in scr(f'=h/{s}:')),scr(f'=h/{s}:'))
    if k=='gone':
        e.rnew('cat'); e.up(); e.attach('=h/0'); e.L('send-keys','-t','=h/0:','C-d'); ck('last session exit removes it',until(lambda:LS()==['base']),LS()); e.wait(1.5); ck('remote not restarted','no server' in e.R('ls') or 'error connecting' in e.R('ls'),e.R('ls')); ck('state',': h [disconnected]' in e.L('remote-list'),e.L('remote-list'))
        e.L('remote-refresh','h'); e.wait(2.5); print('   ',e.L('remote-list'))
    if k=='auth':
        e.rnew('cat'); e.up(); e.attach('=h/0'); open(e.d+'/bin/ssh','w').write(f'#!/bin/sh\necho x >> {e.d}/tries\necho "u@h: Permission denied (publickey)." >&2\nexit 255\n'); e.drop(); e.wait(6); n=len(open(e.d+'/tries').read())//2; ck('stops retrying on auth failure',n==1 and 'failed' in e.L('remote-list') and 'Permission' in e.L('remote-list'),(n,e.L('remote-list'))); ck('session kept','h/0' in LS())
    if k=='remove':
        e.rnew('cat'); e.R('split-window','-t','0:','cat'); e.R('new-window','-t','0:','cat'); e.up(); e.attach('=h/0'); e.L('rename-session','-t','=h/0','mine'); e.L('link-window','-s','=mine:0','-t','=base:9'); e.L('remote-refresh','h',';','remote-remove','h'); e.wait(1)
        ck('renamed session removed',LS()==['base'],LS()); ck('linked window removed',len(e.L('list-windows','-t','base').split('\n'))==1,e.L('list-windows','-t','base')); ck('remote untouched',len(e.R('list-panes','-a').split('\n'))==3); e.L('remote-add','h'); ck('can mount again',until(lambda:'h/0' in LS()),LS()); ck('bad target refused','bad ssh target' in e.L('remote-add','z','--','-oProxyCommand=x'),e.L('remote-add','z','--','-oProxyCommand=x'))
    if k=='kill':
        e.rnew('cat')
        for i in range(3): e.R('split-window','-t','0:','cat')
        e.R('new-window','-t','0:','-n','two','cat'); e.R('new-window','-t','0:','-n','three','cat'); e.up(); e.attach('=h/0'); np=lambda:len(e.R('list-panes','-t','=0:0').split('\n'))
        p=e.R('display','-p','-t','=0:0.1','#{pane_id}'); e.L('kill-pane','-t','=h/0:0.1'); ck('kill-pane kills the right remote pane',until(lambda:np()==3) and p not in e.R('list-panes','-t','=0:0','-F','#{pane_id}').split('\n')); ck('and closes here',until(lambda:same('0')))
        e.L('kill-pane','-a','-t','=h/0:0.0'); ck('kill-pane -a',until(lambda:np()==1 and same('0')))
        e.L('kill-pane','-t','=h/0:two'); ck('killing the only pane closes the window',until(lambda:'two' not in rw() and 'two' not in lw()),(rw(),lw()))
        e.L('kill-window','-t','=h/0:three'); e.wait(.7); ck('kill-window kills it on the remote and here','three' not in rw() and 'three' not in lw(),(rw(),lw()))
        e.L('new-window','-t','=base:'); e.L('kill-pane','-t','=base:1'); ck('local panes unaffected',len(e.L('list-windows','-t','=base').split('\n'))==1)
        os.rename(e.d+'/bin/ssh',e.d+'/bin/x'); e.drop(); until(lambda:'reconnecting' in e.L('remote-list')); ck('refused offline','not connected' in e.L('kill-pane','-t','=h/0:0')); ck('pane kept','h/0' in LS())
    if k=='killall':
        e.rnew('cat')
        for x in 'bcde': e.R('new-session','-d','-s',x,'cat')
        for x in ('w1','w2','w3','w4'): e.R('new-window','-t','0:','-n',x,'cat')
        e.up(); e.attach('=h/0'); RS=lambda:e.R('ls','-F','#S').split('\n'); e.L('new-session','-d','-s','loc')
        e.L('kill-session','-t','=h/b'); ck('kill-session',until(lambda:'b' not in RS() and 'h/b' not in LS()),(RS(),LS()))
        e.L('select-window','-t','=h/0:w4'); e.L('choose-tree','-w','-t','=h/0:'); e.wait(.6); os.write(e.fd,b'x'); e.wait(.4); os.write(e.fd,b'y'); ck('kill in tree view',until(lambda:'w4' not in rw() and 'w4' not in lw()),(rw(),lw())); os.write(e.fd,b'q')
        e.L('link-window','-s','=h/0:w3','-t','=loc:9'); e.L('kill-window','-t','=h/0:w3'); ck('window linked elsewhere closes there too',until(lambda:'w3' not in e.L('list-windows','-a')+e.R('list-windows','-a')))
        e.L('kill-window','-a','-t','=h/0:w1'); ck('kill-window -a',until(lambda:rw()==['w1']==lw()),(rw(),lw()))
        os.rename(e.d+'/bin/ssh',e.d+'/bin/x'); e.drop(); until(lambda:'reconnecting' in e.L('remote-list')); ck('window kill refused offline','not connected' in e.L('kill-window','-t','=h/0:w1')); ck('session kill refused offline','not connected' in e.L('kill-session','-t','=h/c'))
        os.rename(e.d+'/bin/x',e.d+'/bin/ssh'); until(lambda:'ready' in e.L('remote-list'),14); e.wait(1.5); ck('nothing lost',sorted(RS())==['0','c','d','e'],RS())
        e.L('kill-session','-a','-t','=base'); ck('kill-session -a',until(lambda:LS()==['base'] and '0' not in RS() and 'c' not in RS()),(LS(),RS()))
        e.R('new-session','-d','-s','keep','cat'); e.L('remote-remove','h'); e.L('remote-add','h'); until(lambda:'h/keep' in LS()); e.L('remote-remove','h'); e.wait(.5); ck('remote-remove leaves the remote running',RS()==['keep'] and LS()==['base'],(RS(),LS()))
        e.L('remote-add','h'); until(lambda:'h/keep' in LS()); e.L('kill-server'); e.wait(.8); ck('local kill-server leaves the remote running',RS()==['keep'],RS()); e.L('new-session','-d','-s','base')
    if k=='empty':
        e.L('new-session','-d','-s','base'); e.L('remote-add','h','host','it\'s'); ck('named session created on an empty remote',until(lambda:"h/it's" in LS()),LS()); e.wait(1); ck('only that one',e.R('ls','-F','#S')=="it's",e.R('ls'))
    if k=='syncpanes':
        e.rnew('cat'); e.R('split-window','-t','0:','cat'); e.up(); e.attach('=h/0'); e.L('set','-w','-t','=h/0:','synchronize-panes','on'); os.write(e.fd,b'both'); e.wait(1); ck('synchronize-panes',all('both' in rs(f'=0:.{i}') for i in (0,1)))
    if k=='zoom':
        prog=f'{sys.executable} {e.d}/winch.py'; e.rnew(prog); e.R('split-window','-h','-t','0:','cat'); e.R('select-pane','-t','=0:.0'); e.up(); e.attach('=h/0')
        z='#{window_zoomed_flag} #{pane_width}x#{pane_height}'; lz=lambda i=0:e.L('display','-p','-t',f'=h/0:.{i}',z); rz=lambda i=0:e.R('display','-p','-t',f'=0:.{i}',z)
        def both(want,i=0,txt=True): return until(lambda:lz(i)==rz(i) and lz(i).startswith(want) and (not txt or scr(f'=h/0:.{i}')==rs(f'=0:.{i}') and scr(f'=h/0:.{i}').startswith(lz(i)[2:]+':')))
        info=lambda i=0:(lz(i),rz(i),scr(f'=h/0:.{i}')[:90],rs(f'=0:.{i}')[:90])
        Z=lambda i=0:e.L('resize-pane','-Z','-t',f'=h/0:.{i}')
        ck('split first',both('0 '),info()); Z(); ck('zoom reaches the program',both('1 120x39'),info()); e.wait(1); ck('and stays',both('1 120x39'),info()); Z(); ck('unzoom',both('0 ') and same(),info())
        for n in range(5): Z()
        e.wait(1); ck('fast toggling ends zoomed',both('1 120x39'),info())
        e.L('resize-window','-t','=h/0:','-x','100','-y','30'); ck('resize while zoomed',both('1 100x30'),info()); e.L('set','-uw','-t','=h/0:','window-size'); e.L('resize-window','-A','-t','=h/0:'); ck('and back',both('1 120x39'),info())
        e.L('select-pane','-Z','-t','=h/0:.1'); ck('zoom moves to another pane',both('1 120x39',1,False),info(1)); e.L('select-pane','-t','=h/0:.0'); ck('selecting a pane unzooms',both('0 ') and same(),info())
        e.R('resize-pane','-Z','-t','=0:.0'); ck('zoomed on the remote',both('1 120x39'),info()); e.R('resize-pane','-Z','-t','=0:.0'); ck('unzoomed on the remote',both('0 ') and same(),info())
        Z(); both('1 '); e.L('split-window','-v','-t','=h/0:.0'); ck('split unzooms',both('0 ') and until(same) and len(e.R('list-panes','-t','=0:').split('\n'))==3,info()); e.L('kill-pane','-t','=h/0:.1'); until(same)
        e.L('split-window','-Z','-v','-t','=h/0:.0'); ck('split -Z',both('1 120x39',1,False),info(1)); e.wait(1); ck('split -Z stays',both('1 120x39',1,False),info(1)); e.L('kill-pane','-t','=h/0:.1'); ck('kill unzooms',both('0 ') and until(same),info())
        os.rename(e.d+'/bin/ssh',e.d+'/bin/x'); e.drop(); until(lambda:'reconnecting' in e.L('remote-list')); Z(); e.wait(.5); os.rename(e.d+'/bin/x',e.d+'/bin/ssh'); until(lambda:'ready' in e.L('remote-list'),14); ck('zoomed while offline',both('1 120x39'),info())
        e.drop(); e.wait(.3); until(lambda:'ready' in e.L('remote-list'),14); e.wait(1); ck('zoom survives a reconnect',both('1 120x39'),info())
        e.L('remote-remove','h'); e.L('remote-add','h'); e.mounted(); ck('mounting a zoomed window',until(lambda:lz()[:1]==rz()[:1]=='1' and lz()==rz()),info())
finally:
    ck('local server healthy','base' in LS(),LS()); e.down()
sys.exit(len(fails) != 0)
