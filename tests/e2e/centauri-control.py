#!/usr/bin/env python3
"""Exercise actual Wi-Fi control command flow with bounded Win32 API transport."""
import argparse,hashlib,json,subprocess
from pathlib import Path
ROOT=Path(__file__).resolve().parents[2]
CASES=['connect','partial-output','status','disconnect','invalid-action','open-failure','wrong-abi',
       'bad-count','bad-ssid','short-reply','unsupported-security','invalid-selection','noninteractive',
       'short-password','interrupted','echo-failure','crypto-failure','connect-failure','output-failure']
def main():
 p=argparse.ArgumentParser();p.add_argument('--out',type=Path,required=True);a=p.parse_args();out=a.out.resolve();out.mkdir(parents=True,exist_ok=False)
 inc=out/'include';inc.mkdir()
 header=ROOT/'tests/e2e/centauri-control-host.h'
 for name in ['windows.h','winioctl.h','bcrypt.h','shellapi.h']:(inc/name).write_text('#include "'+str(header)+'"\n')
 source=ROOT/'drivers/AppleCentauriWifi/CentauriWifiControl.c';fixture=ROOT/'tests/e2e/centauri-control-host.c'
 flags=['clang','-std=c17','-Wall','-Wextra','-Werror','-g','-fsanitize=address,undefined','-I',str(inc)]
 commands=[flags+['-DCEN_CONTROL_TEST','-Dmain=CentauriControlMain','-c',str(source),'-o',str(out/'control.o')],
           flags+[str(fixture),str(out/'control.o'),'-o',str(out/'control-replay')]]
 for command in commands:
  r=subprocess.run(command,capture_output=True,text=True);(out/f'compile-{len(list(out.glob("compile-*")))}.log').write_text(r.stdout+r.stderr)
  if r.returncode:raise RuntimeError(r.stderr)
 rows=[]
 for case in CASES:
  r=subprocess.run([str(out/'control-replay'),case],capture_output=True,text=True,timeout=10)
  log=out/(case+'.log');log.write_text(r.stdout+r.stderr)
  if r.returncode:raise RuntimeError(f'{case} failed; see {log}')
  rows.append({'case':case,'exit_code':r.returncode,'log_sha256':hashlib.sha256(log.read_bytes()).hexdigest()})
 files=[source,fixture,header,Path(__file__),ROOT/'docs/j813-wifi-control-integration.md']
 result={'result':'passed','hardware_accessed':False,'scope':'actual command flow; Win32 IO/crypto substituted, no radio or Windows runtime claim',
         'commands':commands,'sources':{str(x.relative_to(ROOT)):hashlib.sha256(x.read_bytes()).hexdigest() for x in files},'cases':rows}
 (out/'result.json').write_text(json.dumps(result,indent=2)+'\n');print(json.dumps({'result':'passed','cases':len(rows),'receipt':str(out/'result.json')}))
if __name__=='__main__':main()
