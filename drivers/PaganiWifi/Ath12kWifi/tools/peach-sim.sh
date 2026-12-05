#!/bin/bash
# The whole stack against tests/stack_sim.c on the host, the peach entry's cold-boot calibration cases and the original WCN7850 run: builds everything
# from the trees tools/prepare.sh left (it runs it first) with AddressSanitizer, so a power down that leaves a stale pointer behind fails here.
# Needs deps/ (tools/fetch-sources.sh). Objects and logs go to $1 (default out/sim). Exit 0 when every case passes.
set -euo pipefail
cd "$(dirname "$0")/.." || exit 2
OUT=${1:-out/sim}
case "$OUT" in /*) ;; *) OUT=$PWD/$OUT ;; esac
bash tools/prepare.sh || exit 2
rm -rf "$OUT"; mkdir -p "$OUT/obj"
python3 - "$OUT" <<'BUILD'
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
import subprocess,sys
root=Path.cwd();out=Path(sys.argv[1])
flags=['-std=gnu11','-O1','-g','-fsanitize=address,undefined','-fno-sanitize-recover=all',
       '-fno-omit-frame-pointer','-DCONFIG_ATH12K_DEBUG','-DCONFIG_CFG80211=1','-DCONFIG_MAC80211=1',
       '-DCONFIG_MAC80211_STA_HASH_MAX_SIZE=0','-DCONFIG_MAC80211_RC_DEFAULT=""',
       '-fno-strict-aliasing','-fwrapv','-Wno-incompatible-pointer-types','-Wno-pointer-sign',
       '-Wno-macro-redefined','-include','lx_pci.h']
for name in ('shim/include','include','out/pinned','src','out','out/ath12k-src'):
    flags+=['-I',str(root/name)]
jobs=[]
for line in ['tests/stack_sim.c',*(root/'tools/sources.txt').read_text().splitlines()]:
    line=line.strip()
    if not line or line.startswith('#') or line=='ath12k:qmi.c':continue
    tree,_,name=line.partition(':') if ':' in line else ('','',line)
    base={'ath12k':'out/ath12k-src','mhi':'out/mhi-src','qmi':'out/os-src',
          'mac80211':'out/mac80211','cfg80211':'out/cfg80211','crypto':'out/crypto','generated':'out'}.get(tree,'')
    source=root/base/name
    extra=['-I',str(root/base)] if base else []
    if tree=='generated':extra+=['-I',str(root/'out/cfg80211')]
    if name.startswith('src/nw_cfg80211_'):extra+=['-I',str(root/'out/cfg80211')]
    if name in ('src/nw_fils.c','src/nw_crypto_mac80211.c'):extra+=['-I',str(root/'out/mac80211')]
    if tree=='crypto' or name=='src/nw_crypto_mac80211.c':
        extra+=['-I',str(root/'shim/crypto'),'-I',str(root/'out/crypto')]
    if tree=='crypto' and name=='aes-siv.c':
        extra+=['-Daes_siv_encrypt=nw_aes_siv_encrypt','-Daes_siv_decrypt=nw_aes_siv_decrypt']
    if tree=='ath12k' and '/' in name:extra+=['-I',str(source.parent)]
    obj=out/'obj'/(line.replace(':','_').replace('/','_')+'.o')
    jobs.append((source,obj,extra))
def compile(job):
    source,obj,extra=job
    result=subprocess.run(['clang',*extra,*flags,'-c',str(source),'-o',str(obj)],capture_output=True,text=True)
    obj.with_suffix('.log').write_text(result.stdout+result.stderr)
    if result.returncode:raise RuntimeError(str(source)+'\n'+result.stderr[-5000:])
with ThreadPoolExecutor(8) as pool:list(pool.map(compile,jobs))
subprocess.run(['clang','-fsanitize=address,undefined',*[str(obj) for _,obj,_ in jobs],'-o',str(out/'sim')],check=True)
BUILD
[ -x "$OUT/sim" ] || { echo "peach-sim: the simulation did not build" >&2; exit 2; }
fail=0
export ASAN_OPTIONS=detect_leaks=0
"$OUT/sim" > "$OUT/wcn7850.log" 2>&1 || { echo "FAIL wcn7850: exit $?"; fail=1; }
grep -q 'after run: stage=2 scans=0 err=0 dev-stage=4' "$OUT/wcn7850.log" && echo "PASS wcn7850 (the run without PEACH)" || { echo "FAIL wcn7850: see $OUT/wcn7850.log"; fail=1; }
for c in ${PEACH_CASES:-host self late stuck dead nocal noaux nocaps auxstate switchunsupported grantunsupported calfail modefail switchfail grantfail switchtimeout granttimeout caltimeout offfail auxfail auxtimeout calunsupported}; do
  rc=0; PEACH=$c "$OUT/sim" > "$OUT/$c.log" 2>&1 || rc=$?
  grep -E '^(FAIL|peach )' "$OUT/$c.log" || true
  if [ $rc = 0 ] && grep -q "^PASS peach $c\$" "$OUT/$c.log"; then echo "PASS peach $c"; else echo "FAIL peach $c: exit $rc, see $OUT/$c.log"; fail=1; fi
done
exit $fail
