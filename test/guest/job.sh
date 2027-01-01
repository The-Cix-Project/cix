# Runs inside the guest. @KNOWN@ = every known test, slowest first; tests
# the change has added run after them. @LANES@ = how many at once.
export PATH=/usr/bin:/bin:/usr/sbin:/sbin HOME=/build
export CIX_RECIPES_DIR=/build/cbsws/src/cix-recipes/recipes TMPDIR=/build/cbsws/build/selftest-tmp
cd /build/cbsws/src/cix/cix || exit 90
find . -mindepth 1 -maxdepth 1 ! -name build-inputs -exec rm -rf {} +
tar -xf /dev/vdd --exclude=./build-inputs --exclude=./build -C . && [ -f Makefile ] || { echo "JOB NOSOURCE"; exit 93; }
V=CIX_VERSION=0.3.0-1
built() { grep -aE '(error|warning): |undefined|Error [0-9]+$|No rule' "$1" | tail -20 | cut -c1-400 | sed 's/^/JOB BUILDFAIL /'; echo "JOB BUILDFAIL end"; exit 91; }
make -j8 $V build/cix-init build/cixd build/cixctl build/mkbootroot build/cix-install build/cix-recover build/mkinstalleriso build/cix-boot.efi build/cix-xorriso > /run/make.log 2>&1 || built /run/make.log
printf 'include Makefile\nlist-them:\n\t@echo $(SELFTESTS)\nhelp-them:\n\t@echo $(SELFTEST_HELPERS)\n' > /run/l.mk
ALL=" $(make -s -f /run/l.mk list-them) " || built /run/l.mk
H=$(make -s -f /run/l.mk help-them)
RUN=
for n in @KNOWN@; do
  case "$ALL" in *" build/$n "*) RUN="$RUN build/$n" ;; *) echo "JOB MISSING $n" ;; esac
done
KNOWN=" @KNOWN@ "
for t in $ALL; do
  case "$KNOWN" in *" ${t##*/} "*) ;; *) RUN="$RUN $t"; echo "JOB NEW ${t##*/}" ;; esac
done
make -j8 $V $RUN $H > /run/make2.log 2>&1 || built /run/make2.log
# LANES tests at once, each with a network, cgroups, /run and /tmp of its
# own (lane.c), the slow ones first. The ones named here have the guest to
# themselves, after the others: test_headroom uses up the process table,
# and test_events needs a log that nothing is written to for 5 seconds.
LANES=@LANES@
ALONE=" test_headroom test_events "
echo "+cpu +cpuset +io +memory +pids" > /sys/fs/cgroup/cgroup.subtree_control
one() {
  local n=${1##*/} a=$SECONDS log=/run/log.${1##*/}
  if timeout -k 5 1200 /build/cbsws/build/guest/lane "$n" "$1" > "$log" 2>&1; then echo "JOB PASS $((SECONDS - a)) $n"; else
    { echo "JOB FAIL $((SECONDS - a)) $n"; { { grep -a "FAIL:" "$log" || grep -a FAIL "$log"; } | head -30; tail -20 "$log"; } | cut -c1-400 | sed "s|^|JOB OUT $n: |"; } > "$log.out"
    cat "$log.out"
  fi
}
LAST=
for t in $RUN; do
  case "$ALONE" in *" ${t##*/} "*) LAST="$LAST $t"; continue ;; esac
  while [ "$(jobs -rp | wc -l)" -ge "$LANES" ]; do wait -n; done
  one "$t" &
done
wait
for t in $LAST; do one "$t"; done
echo "JOB END"
