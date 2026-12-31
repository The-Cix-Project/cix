# Runs inside a guest. @WANT@ = this guest's tests, @KNOWN@ = every known
# test, given to one guest only, which also runs tests the change has added.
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
for n in @WANT@; do
  case "$ALL" in *" build/$n "*) RUN="$RUN build/$n" ;; *) echo "JOB MISSING $n" ;; esac
done
KNOWN=" @KNOWN@ "
[ "$KNOWN" = "  " ] || for t in $ALL; do
  case "$KNOWN" in *" ${t##*/} "*) ;; *) RUN="$RUN $t"; echo "JOB NEW ${t##*/}" ;; esac
done
make -j8 $V $RUN $H > /run/make2.log 2>&1 || built /run/make2.log
for t in $RUN; do
  n=${t##*/}; a=$SECONDS
  if timeout -k 5 1200 $t > /run/t.log 2>&1; then echo "JOB PASS $((SECONDS - a)) $n"; else
    echo "JOB FAIL $((SECONDS - a)) $n"; { grep -a FAIL /run/t.log | head -30; tail -20 /run/t.log; } | cut -c1-400 | sed "s|^|JOB OUT $n: |"
  fi
done
echo "JOB END"
