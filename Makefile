CC := tcc
BUILD := build
CFLAGS := -Wall -Werror -D_GNU_SOURCE -D_FORTIFY_SOURCE=0 -Iinclude -Inetplane/include
DAEMON_CFLAGS := $(CFLAGS) -Idaemon/include -Itest -I$(BUILD)
CLIENT_CFLAGS := $(CFLAGS) -Iclient/include -Idaemon/include
NETPLANE_CFLAGS := $(CFLAGS)

#
# Every netplane translation unit, in one place. LIB_SRCS and two test
# rules used to name netplane/src/rtnetlink.c literally, which was fine
# while it was the only one -- then nl80211.c arrived and cixd failed to
# link with three unresolved references, because the variable had grown
# and the literals had not. One list, referenced everywhere, so the next
# family lands in every binary that needs it without a second edit.
#
NETPLANE_SRCS := netplane/src/rtnetlink.c netplane/src/nl80211.c

LIB_SRCS := src/btrfs.c src/cgroup.c src/mountns.c src/ns_create.c src/container.c src/container_net.c src/container_dev.c src/container_caps.c $(NETPLANE_SRCS)
DAEMON_SRCS := daemon/src/json.c daemon/src/http.c daemon/src/websocket.c daemon/src/exec.c daemon/src/headroom.c daemon/src/registry.c daemon/src/staticfile.c daemon/src/network.c daemon/src/persist.c daemon/src/dns.c daemon/src/ldap.c daemon/src/ldaptoken.c daemon/src/pki.c daemon/src/pkicrypto.c daemon/src/trustanchor.c daemon/src/api_trust.c daemon/src/releasekey.c daemon/src/base64.c daemon/src/forgecommit.c daemon/src/pkgsource.c daemon/src/pkgrepo.c daemon/src/catalogue.c daemon/src/elfcheck.c daemon/src/pkg.c daemon/src/curlfetch.c daemon/src/device.c daemon/src/devicestate.c daemon/src/devicematch.c daemon/src/devicegrant.c daemon/src/devicegrantbuild.c daemon/src/devicemap.c daemon/src/image.c daemon/src/containerdef.c daemon/src/depsecret.c daemon/src/installq.c daemon/src/siteconfig.c daemon/src/daemon_config.c daemon/src/tlsconn.c daemon/src/quotamap.c daemon/src/swap.c daemon/src/fsflags.c daemon/src/logstore.c daemon/src/logread.c daemon/src/disk.c daemon/src/diskrole.c daemon/src/diskformat.c daemon/src/diskpart.c daemon/src/disksnap.c daemon/src/scrub.c daemon/src/sysctlconfig.c daemon/src/kmod.c daemon/src/kmodconfig.c daemon/src/kmodpolicy.c daemon/src/kmodscan.c daemon/src/ping.c daemon/src/resolv.c daemon/src/ntp.c daemon/src/syslogfwd.c daemon/src/hostproc.c daemon/src/connthrottle.c daemon/src/treecopy.c daemon/src/treesize.c daemon/src/datadir.c daemon/src/rootfsdiff.c daemon/src/storageplacement.c daemon/src/storagemigrate.c daemon/src/backupconfig.c daemon/src/pwhash.c daemon/src/vendor/bcrypt.c daemon/src/vendor/blowfish.c daemon/src/hostauth.c daemon/src/credcheck.c daemon/src/ldapclient.c daemon/src/subid.c daemon/src/serverhealth.c daemon/src/volume.c daemon/src/volumebackup.c daemon/src/cpreserve.c daemon/src/pkgpolicy.c daemon/src/imagepolicy.c daemon/src/bootconsole.c daemon/src/esp.c daemon/src/stallwatch.c daemon/src/kernelpolicy.c daemon/src/srcpolicy.c daemon/src/srcdepth.c daemon/src/srcupstream.c daemon/src/srcfeed.c daemon/src/srcrecord.c daemon/src/srctrust.c daemon/src/pkgbad.c daemon/src/upstreamkeys.c daemon/src/pgpverify.c daemon/src/srcresolve.c daemon/src/pipeline.c daemon/src/pipelineview.c daemon/src/scheduler.c daemon/src/api_srcpolicy.c daemon/src/ksm.c daemon/src/zswap.c daemon/src/wireless.c daemon/src/quotamode.c daemon/src/mcp.c daemon/src/dhcp.c daemon/src/signingkeys.c daemon/src/childdiag.c daemon/src/osrelease.c daemon/src/partlabel.c daemon/src/netconf.c daemon/src/apiroute.c daemon/src/apiresp.c daemon/src/api_network.c daemon/src/api_storage.c daemon/src/api_pki.c daemon/src/api_ldap.c daemon/src/api_image.c daemon/src/api_dns.c daemon/src/api_logs.c daemon/src/api_hostauth.c daemon/src/api_volume.c daemon/src/api_swap.c daemon/src/api_route.c daemon/src/api_keys.c daemon/src/api_resolv.c daemon/src/api_syslog.c daemon/src/api_sysctl.c daemon/src/api_kmod.c daemon/src/api_ntp.c daemon/src/config.c daemon/src/jsondiff.c daemon/src/api_config.c daemon/src/containerpath.c daemon/src/cixinit_table.c daemon/src/procfuse.c daemon/src/proctitle.c daemon/src/nsswitch.c daemon/src/cbsrecipe.c daemon/src/cbstext.c daemon/src/cbsevents.c daemon/src/bzimage.c daemon/src/events.c daemon/src/handover.c daemon/src/rootswitch.c daemon/src/rootslot.c daemon/src/routeconfig.c daemon/src/firmware.c daemon/src/fwscan.c daemon/src/modeswitch.c daemon/src/modeswitch_usb.c daemon/src/modeswitchd.c
CLIENT_SRCS := client/src/httpclient.c daemon/src/json.c

#
# The tests that need nothing but a filesystem: no daemon to fork, no
# containers, no privileged namespaces. They can run anywhere the tree
# can be built, which is what makes them usable as a build gate on a
# Cix host (issue #224).
#
# Every hostbuild already COMPILES all ~85 test binaries -- `all`
# depends on them -- and then throws them away. Running these costs
# seconds and turns that waste into a gate.
#
# What they guard is not incidental: the generated REST surface
# (test_apigen's deliberate route count), the documentation indexes,
# the gcc-exception count that enforces ADR-0224, the ELF install gate,
# and treecopy's device-node handling. Several of those caught real
# mistakes the day this target was written.
#
# The daemon-linked tests are deliberately NOT here: they fork a real
# cixd and need root and a writable data directory, which is a
# different question and needs its own answer.
#
SELFTESTS = \
	$(BUILD)/test_apigen $(BUILD)/test_apiroute $(BUILD)/test_api_surfaces \
	$(BUILD)/test_docindex $(BUILD)/test_web_vt $(BUILD)/test_web_tree $(BUILD)/test_web_palette $(BUILD)/test_web_syntax $(BUILD)/test_web_form $(BUILD)/test_secrets \
	$(BUILD)/test_clitree $(BUILD)/test_diskrole \
	$(BUILD)/test_curl_guards $(BUILD)/test_curlfetch_resume \
	$(BUILD)/test_timebounds \
	$(BUILD)/test_procfuse \
	$(BUILD)/test_lint $(BUILD)/test_naming $(BUILD)/test_announce $(BUILD)/test_events_drift $(BUILD)/test_disksnap $(BUILD)/test_scrub $(BUILD)/test_recipe_docs $(BUILD)/test_pkicrypto $(BUILD)/test_trustanchor $(BUILD)/test_forgecommit $(BUILD)/test_pkgsource $(BUILD)/test_pkgrepo $(BUILD)/test_catalogue $(BUILD)/test_srcfeed $(BUILD)/test_srcrecord $(BUILD)/test_srctrust $(BUILD)/test_pkgbad $(BUILD)/test_versioning $(BUILD)/test_http_put \
	$(BUILD)/test_osrelease \
	$(BUILD)/test_json $(BUILD)/test_jsondiff $(BUILD)/test_nsswitch $(BUILD)/test_nicreport \
	$(BUILD)/test_mkinstalleriso_args $(BUILD)/test_controlplane_programs \
	$(BUILD)/test_cbsrecipe $(BUILD)/test_cbstext $(BUILD)/test_cbsevents $(BUILD)/test_devicestate $(BUILD)/test_devicegrant $(BUILD)/test_kmodpolicy $(BUILD)/test_devicematch \
	$(BUILD)/test_mcp $(BUILD)/test_mcp_exposure \
	$(BUILD)/test_blocking_waits $(BUILD)/test_startup_steps $(BUILD)/test_hostroll_verdict $(BUILD)/test_route_verdict $(BUILD)/test_rootslot_verdict $(BUILD)/test_rootslot $(BUILD)/test_firmware $(BUILD)/test_fwacquire_verdict $(BUILD)/test_modeswitch $(BUILD)/test_dhcprelay $(BUILD)/test_dhcpdconf $(BUILD)/test_handover_record $(BUILD)/test_rootswitch $(BUILD)/test_listenbind $(BUILD)/test_bootorder $(BUILD)/test_daemon_config \
	$(BUILD)/test_elfcheck $(BUILD)/test_elfcheck_gcc \
	$(BUILD)/test_treecopy $(BUILD)/test_logread $(BUILD)/test_childdiag $(BUILD)/test_bzimage $(BUILD)/test_toolcapture $(BUILD)/test_ldaptoken $(BUILD)/test_shellwords \
	$(BUILD)/test_stallwatch_steps $(BUILD)/test_netname_record \
	$(BUILD)/test_kernelpolicy $(BUILD)/test_releasekey $(BUILD)/test_subid  \
	$(BUILD)/test_partlabel $(BUILD)/test_pkg_finalize $(BUILD)/test_fresh_output_dir $(BUILD)/test_datadir $(BUILD)/test_rootfsdiff $(BUILD)/test_volumebackup \
	$(BUILD)/test_pgpverify $(BUILD)/test_upstreamkeys $(BUILD)/test_srcdepth $(BUILD)/test_srcupstream $(BUILD)/test_srcpolicy $(BUILD)/test_srcresolve $(BUILD)/test_pipeline $(BUILD)/test_scheduler \
	$(BUILD)/test_btrfs $(BUILD)/test_toolchain \
	$(BUILD)/test_cix_init $(BUILD)/test_cixinit_table  \
	$(DAEMON_SELFTESTS)

#
# Daemon-linked tests that a build container CAN run (#224).
#
# These fork a real cixd, bind a port and write a data directory, and
# every one of them was measured passing inside a composed build
# container (probe-selftest-env/4) before being listed here. That
# probe is the whole reason this list exists rather than being guessed:
# of 86 test binaries, 35 pass in that environment, and the gate was
# running 15.
#
# What a build container CANNOT do, measured directly rather than
# assumed: unshare(CLONE_NEWNET), unshare(CLONE_NEWNS), mount(), or
# create a cgroup. So everything that makes a real container, bridge or
# namespace is out, and stays out until #224's option 2 or 3 exists.
#
# Four network tests were excluded here on a claim that turned out to be
# WRONG, and the correction is worth keeping because the wrong version
# was plausible. probe-selftest-env/4 saw cix-ctnet0, cix-test0, vt-a
# and vt-b from inside a build container and I read that as tests
# "passing" by mutating the build host.
#
# They were not. A build container has its OWN network namespace --
# CLONE_NEWNET is in the default clone flags, src/container.c says so in
# as many words ("a container with its own netns but no networks (every
# build sandbox)"), the host reports none of those devices afterwards,
# and probe 5 settled it directly: /proc/net/dev, which IS per-netns,
# lists only lo and sit0, and /proc/self/ns/net is net:[4026532278].
# The devices were created by the tests INSIDE that isolation and died
# with the container.
#
# So they are in. What made the original claim believable was reading
# /sys/class/net, which is not per-netns when /sys is bind-mounted -- it
# happens not to be bind-mounted here, but the reasoning was wrong
# either way.
#
# test_rtnetlink is here only because the cix recipe declares
# pkg_build_caps="CAP_SYS_ADMIN" (#224): it needs CLONE_NEWNET, which a
# build container is refused without it. Measured both ways -- 35 of 86
# tests pass in a plain build container and 36 with the capability, so
# the capability is real and, on its own, worth exactly one test. What
# stops the other 50 is not privilege: they want a real kernel image,
# dnsmasq, an ld-linux path, or seeded package artifacts, and one still
# fails container_create with EINVAL rather than EPERM.
#
# Two are still out, on filesystem grounds rather than network ones, and
# deliberately unverified rather than assumed safe:
#
#   test_esp                 reads/writes real boot paths
#   test_boot_console        the same
#
# And one that the probe reported passing and the gate then caught
# failing, which is the more interesting kind of exclusion:
#
#   test_dual_console        needs a real console. It passed when run
#                            alone in the probe and failed in the gate
#                            ("echo of hello-from-a never appeared on
#                            console A"), so it is non-deterministic
#                            here rather than simply unsupported. #224's
#                            own classification already put four tests
#                            in a "needs real consoles" bucket and this
#                            is one of them; the probe gave a false
#                            positive and the gate is what found it.
#
# test_apishape joined in 0.2.57-465 (cix#575). It walks every
# parameterless GET in the generated shape table and asserts a 200
# carries the keys its schema declares required -- the link ADR-0218
# built for routes and nobody had built for response bodies, which is
# how cix#574 shipped a blank verdict on 172 catalogue rows past four
# green API gates. Daemon-linked because the only honest way to ask
# what a handler sends is to ask the handler.
#
DAEMON_SELFTESTS = \
	$(BUILD)/test_web $(BUILD)/test_backup_config \
	$(BUILD)/test_network_interfaces $(BUILD)/test_routes \
	$(BUILD)/test_management_address $(BUILD)/test_storage_placement \
	$(BUILD)/test_factory_reset $(BUILD)/test_hostauth $(BUILD)/test_https_chain \
	$(BUILD)/test_config_roundtrip $(BUILD)/test_ldap \
	$(BUILD)/test_kmod $(BUILD)/test_layout_upgrade \
	$(BUILD)/test_signing_keys $(BUILD)/test_stallwatch $(BUILD)/test_logread_live $(BUILD)/test_sysctl \
	$(BUILD)/test_system_update $(BUILD)/test_tls_throttle $(BUILD)/test_rtnetlink \
	$(BUILD)/test_apishape $(BUILD)/test_events $(BUILD)/test_mcp_gateway \
	\
	$(DAEMON_SELFTESTS_2)

#
# Thirty more (#224), measured rather than assumed.
#
# The full set of tests that run nowhere was built with "make all" and
# run twice in a build container, 73 each time. Both runs were
# identical: 50 pass, 22 fail, 0 timeout, and not one test differed
# between them. Two runs because the comment above records a probe
# giving a false positive that only the gate caught, and a flaky test
# here fails every future cix build -- one data point was not enough to
# spend that on.
#
# These are the 50 minus the 18 already above, minus the three held out
# deliberately -- test_esp and test_boot_console for touching real boot
# paths, test_dual_console for being non-deterministic. All three PASSED
# both runs and are still excluded, because passing is not the only
# question those exclusions were answering.
#
# The 22 that fail are not mysteries: eleven want the hand-fetched
# build-inputs trees (a real kernel image, the ADR-0209 artifact floor
# -- three of those eleven are in FLOOR_SELFTESTS below now that the cix
# recipe stages the floor, #485),
# five want something the image has not got (dnsmasq, a GPU, loop
# devices, Debian host libraries), and six were unexplained and worth
# investigating rather than papering over. #224 records each.
#
# test_pki is the thirtieth, and came out of that unexplained six
# (#417). It was not failing for an environment reason at all: every
# container create in it failed because `make selftest` did not build
# cix-init, container_create() refuses outright without it, and the
# recipe happened to build it in an earlier step -- so the gate worked
# while the target did not stand on its own. Fixing that unmasked three
# real defects the exclusion had been hiding (an argv overrun in PKI
# export/import, an uninitialised SAN offset that corrupted extension
# names, and a post-CA-reset redelivery that wrote into a running
# container with persist_atomic_write(), the one writer #276 measured as
# invisible through a mounted overlay). An excluded test does not stop
# costing; it stops reporting.
#
# test_pkg_sync joined in 0.2.57-461 (cix#569). It already asserted that a
# first sync adds the image recipe, and would have caught 460 offering
# image recipes by `.sh` while walking `.json` -- every JSON image recipe
# silently unowned and skipped on 192.168.15.95. It was in no list, so the
# assertion never ran.
#
DAEMON_SELFTESTS_2 = \
	$(BUILD)/test_artifact_export \
	$(BUILD)/test_cli \
	$(BUILD)/test_console_exec \
	$(BUILD)/test_container_dns_servers \
	$(BUILD)/test_container_files \
	$(BUILD)/test_container_lifecycle \
	$(BUILD)/test_container_net \
	$(BUILD)/test_container_pty \
	$(BUILD)/test_deployment \
	$(BUILD)/test_cert_renewal \
	$(BUILD)/test_container_restart \
	$(BUILD)/test_container_stats \
	$(BUILD)/test_cgroup_pressure \
	$(BUILD)/test_handover \
	$(BUILD)/test_daemon \
	$(BUILD)/test_daemon_devices \
	$(BUILD)/test_daemon_net \
	$(BUILD)/test_device_hotplug \
	$(BUILD)/test_devices \
	$(BUILD)/test_dhcp \
	$(BUILD)/test_direct_rootfs \
	$(BUILD)/test_disk_quota \
	$(BUILD)/test_headroom \
	$(BUILD)/test_port_handoff \
	$(BUILD)/test_container_stdio \
	$(BUILD)/test_hostproc \
	$(BUILD)/test_image_recipe \
	$(BUILD)/test_images \
	$(BUILD)/test_networks \
	$(BUILD)/test_ntp \
	$(BUILD)/test_pkg_sync \
	$(BUILD)/test_pki \
	$(BUILD)/test_syslogfwd \
	$(BUILD)/test_system_backup \
	$(BUILD)/test_userns_run \
	$(BUILD)/test_volume \
	\
	$(FLOOR_SELFTESTS) \
	$(BOOT_SELFTESTS)

#
# The tests that need the ADR-0209 artifact floor (#485). The first three were in
# the "eleven want the hand-fetched build-inputs trees" bucket above and
# could not run on a Cix host at all; probe-cix-testreport@26 on
# 192.168.15.95 (2026-09-25) ran all three in a build container and all
# three passed, unchanged.
#
# THEY ONLY RUN IF THE FLOOR IS THERE. test_image_fixture_seed_floor_
# packages() refuses to fabricate an artifact -- it seeds from real
# checksum-verified bytes in build-inputs/floor-artifacts/ or it fails --
# so a `make selftest` without that directory fails these rather
# than skipping them. That is deliberate (ADR-0209) and it is why the
# cix recipe now stages those artifacts as declared sources: the
# Makefile and the recipe have to move together, and a release that
# carries this list without them fails its own selftest.
#
# test_pkg is the package manager's own test and gated nothing until
# now; test_kmod_build gated a shipped feature (#517) through eleven
# releases that each reported SELFTEST: PASS.
#
# test_rolling_restart joined in 0.2.57-452 (ADR-0323 answer 4): it is
# the only proof that a rolled container which fails goes back, and it
# needs the same floor: glibc and rollsvc's build tools come from it.
#
FLOOR_SELFTESTS = \
	$(BUILD)/test_kmod_build \
	$(BUILD)/test_pkg \
	$(BUILD)/test_pkg_cache \
	$(BUILD)/test_rolling_restart

#
# The tests that BOOT what this tree builds (#584), the owner's decision
# of 2026-10-23: a release whose own control-plane root does not boot is
# refused. test_boot assembles a root with build/mkbootroot, partitions
# a disk image, and boots it under qemu and OVMF to "cixd listening on".
# It first passed on a Cix host on 2026-10-23 (probe-cix-bootest@14-1,
# 45.8 s under TCG; no host here has KVM).
#
# Like the floor, these run only with their inputs, and the recipe and
# this list move together. The recipe stages the kernel artifact as
# build-inputs/bzImage, and declares qemu, ovmf, dosfstools and mtools
# plus everything mkbootroot takes from the host-tools root: the test
# passes "/" as that root, so the composed build container must carry
# the cix-hosttools set (cbs, squashfs-tools, util-linux, e2fsprogs,
# btrfs-progs, ca-certificates, openssl).
#
#
# test_boot_ab and test_boot_update joined on 2026-10-23, after
# probe-cix-bootest@15-1 and @17-1 passed them on 192.168.15.95: the A/B
# fallback after a slot's tries run out (102.5 s, four boots), and an
# update staged by do_system_update() and booted from the slot it wrote
# (101.6 s, two boots). Between them they prove the rollback every
# release depends on.
#
#
# test_console_shell and test_console_pki_bootstrap joined the same day,
# the owner's decision, after probe-cix-bootest@20-1 passed both (59.2 s
# and 91.4 s). Until #636 every command typed at a Cix host's console
# lost its output to a pager that could not start, and nothing gated
# the console, so that shipped in every release.
#
#
# test_installer joined on 2026-10-26, the owner's decision, after
# probe-cix-instest@1-6 passed it on 192.168.15.95 (348 s): it builds an
# ISO, installs it twice under qemu and OVMF, and boots the installed
# disk twice. Nothing gated the installer before, and on the way it had
# found that no ISO built with grub 2.14-13 could boot and no
# mkfs.btrfs could run (cix#649, cix#650). It needs the ISO toolchain as
# declared tools, since its tools root is "/" (ADR-0358), and a TMPDIR
# on disk: it writes gigabytes, and a build container's /tmp is a tmpfs
# counted against the build memory budget.
#
BOOT_SELFTESTS = \
	$(BUILD)/test_boot \
	$(BUILD)/test_boot_ab \
	$(BUILD)/test_boot_update \
	$(BUILD)/test_console_shell \
	$(BUILD)/test_console_pki_bootstrap \
	$(BUILD)/test_installer
#
# Two tests were in this list and are deliberately NOT, because they
# fail in a composed build container for reasons that are not defects.
# Recorded rather than silently dropped, since "why isn't this in the
# gate" is the question someone will ask. (A third, test_mkbootroot_
# firmware, drove mkbootroot's ten-argument form; it gated phase 3a's
# release and went with that form in phase 3b, ADR-0371.)
#
#   test_harness  creates a real overlay mount and namespaces. It
#       includes container.h and is a container-runtime test; my
#       original classification looked only at what it links.
#
#   test_dual_console  drives real terminal devices and expects echo
#       back from a console. A build container has no such consoles.
#
#   test_userns_run (#264) is not in this list either, for a different
#       reason worth stating: it does not FAIL in a build container, it
#       SKIPS. It needs a real user-namespaced container to be reachable
#       at all -- without one the container's root is host root, /run is
#       owned by 0 either way, and the test would pass just as happily
#       against the broken code. A build container cannot create one, so
#       gating on it would gate on a skip. It runs in the full suite on a
#       real host, which is where a userns container actually exists.
#
# All of them were caught by running the gate rather than by reasoning
# about it, which is the argument for having it.
#

.PHONY: selftest
#
# Helper binaries some gated tests exec but do not link (#224).
#
# Prerequisites of the gate, not members of it: they are not tests and
# must never be run as one. test_network_interfaces failed its first
# gated build with "build/daemon_child: No such file or directory" --
# it passed in the probe only because the probe ran `make all` and
# happened to have it. A test that needs a fixture the gate does not
# build is a gate that works by accident.
#
# The helper children the tests above fork -- ALL of them, not a chosen
# subset. A missing helper does not fail the build, it fails the test
# that needed it, and the first version of this list proved the point
# within one build: dual_console_child was left out because it reads
# like it belongs to test_dual_console, which is excluded, and
# test_console_exec forks it too. The matrix never caught that because
# "make all" builds every helper; only the gate, which builds exactly
# what is declared, could.
#
# Enumerating them all costs a few seconds of tcc and removes the whole
# class of mistake, which is worth more than a tidy list (#224).
#
# cix-init is first because it is not a test helper at all -- it is
# ADR-0260's PID 1, and container_create() refuses outright without it
# ("cix-init is not beside this daemon's executable"). Every
# container-creating test in the gate therefore needs it, and `make
# selftest` did not build it: the cix recipe happens to build it in an
# earlier step, so the gate worked while the target did not stand on its
# own. Measured the hard way on #417 -- a probe that built cixd and one
# test binary saw every single container create fail, which reads as a
# build-container limitation and is not one.
#
SELFTEST_HELPERS = \
	$(BUILD)/cix-init \
	$(BUILD)/cix-boot.efi \
	$(BUILD)/cix-install \
	$(BUILD)/cix-recover \
	$(BUILD)/cix-xorriso \
	$(BUILD)/mkbootroot \
	$(BUILD)/console_input_child \
	$(BUILD)/console_term_child \
	$(BUILD)/daemon_child \
	$(BUILD)/dev_child \
	$(BUILD)/dual_console_child \
	$(BUILD)/harness_child \
	$(BUILD)/mkinstalleriso \
	$(BUILD)/handoff_child \
	$(BUILD)/stdio_child \
	$(BUILD)/net_child \
	$(BUILD)/net_connect \
	$(BUILD)/output_child \
	$(BUILD)/pty_child \
	$(BUILD)/run_child \
	$(BUILD)/stats_child \
	$(BUILD)/syslog_recv_child \
	$(BUILD)/tcp_listen_child \
	$(BUILD)/ticker_child \
	$(BUILD)/volume_child

#
# The hostile harness (#294, ADR-0246) is deliberately NOT in selftest.
#
# selftest asserts that things work; this asserts that the control plane
# cannot be stopped, and the two answer different questions. It is also
# slow by construction -- it spends real seconds attacking a daemon and
# waiting to see whether it kept answering -- so folding it into the
# per-build suite would tax every build for an acceptance gate that
# belongs at the point of shipping.
#
# It needs the same privileges as any other daemon-linked test: it
# creates real containers.
#
aggressive: $(BUILD)/test_aggressive $(BUILD)/cixd $(BUILD)/daemon_child $(BUILD)/console_term_child
	@$(BUILD)/test_aggressive

#
# The dashboard is the only surface this project ships that no compiler
# ever reads, and that cost a live outage: removing the free-text cmd=
# arm of an if/else left the `else` behind, app.js failed to parse, and
# the whole web UI was down on a deployed release with nothing in any
# gate to catch it.
#
# A textual check cannot catch this class. The broken shape was an
# `else` preceded by `;`, which is perfectly legal after a braceless
# `if` -- so telling the two apart needs a real JavaScript parser.
# The gate that runs on the box is build/test_web_syntax, which links
# the quickjs package (built into cix-builder 2026-09-17) and is in
# SELFTESTS. This target is the dev-sandbox convenience form: node,
# when the sandbox happens to have it, over every web/*.js at once.
# It says plainly when it checked nothing rather than reporting a pass.
#
.PHONY: web-syntax
web-syntax:
	@if command -v node >/dev/null 2>&1; then \
		fail=0; \
		for f in web/*.js; do \
			if node --check "$$f" >/tmp/websyntax.$$$$.log 2>&1; then \
				printf '  %-24s PARSES\n' "$$f"; \
			else \
				printf '  %-24s SYNTAX ERROR\n' "$$f"; \
				cat /tmp/websyntax.$$$$.log; \
				fail=1; \
			fi; \
			rm -f /tmp/websyntax.$$$$.log; \
		done; \
		[ $$fail -eq 0 ] || { echo "WEB SYNTAX: FAIL"; exit 1; }; \
		echo "WEB SYNTAX: PASS"; \
	else \
		echo "WEB SYNTAX: SKIPPED -- no node here, so nothing checked."; \
		echo "  This is not a pass. The dashboard ships unparsed on this host."; \
	fi

selftest: $(SELFTESTS) $(SELFTEST_HELPERS)
	@fail=0; \
	for t in $(SELFTESTS); do \
		printf '  %-34s ' "$$(basename $$t)"; \
		a=$$(date +%s); \
		if $$t >/tmp/selftest.$$$$.log 2>&1; then \
			echo "PASS ($$(($$(date +%s) - a)) s)"; \
		else \
			echo FAIL; \
			sed 's/^/      /' /tmp/selftest.$$$$.log; \
			fail=1; \
		fi; \
		rm -f /tmp/selftest.$$$$.log; \
	done; \
	if [ $$fail -ne 0 ]; then echo "SELFTEST: FAIL" >&2; exit 1; fi; \
	echo "SELFTEST: PASS"

#
# testreport -- run EVERY test binary `all` builds, not just the gated
# SELFTESTS subset, and report per-test results (#224, cix#487).
#
# This is the loop the cix-tests shell recipe carried inline. It lives
# here because a CPDL recipe cannot express it: `run` has timeout and
# allow_failure for one command, and `args glob` expands a pattern into
# ONE command's arguments, but there is no per-match iteration, and an
# interpreter is not a valid run executable (CPDL-E3006). A make target
# is an ordinary command either recipe format can run.
#
# REPORTS, DOES NOT GATE: it exits 0 whatever the results, as the shell
# recipe did, because there is no baseline yet. Each test gets
# TESTREPORT_TIMEOUT seconds, and a hung one is reported as TIMEOUT
# rather than stalling the run. Logs go under $(BUILD) rather than /tmp,
# which Cix's minimal images do not carry.
#
# After each test it prints how much /run holds. The daemon-linked tests
# keep their data directories there (tmpfs, charged to the build's
# memory cgroup), and a run that filled the 2 GiB of
# /cix-workload/cix-pkgbuild was OOM-killed (probe-cix-testreport@7-1,
# 192.168.15.95, 2026-09-23).
#
# Naming tests in TESTREPORT_ONLY means diagnosing them, so every
# run's log is printed, passing or not. A pass that is one burst
# frame at exit and a pass that is four live frames are different
# outcomes, and the summary line cannot tell them apart.
#
# A test name may be repeated in TESTREPORT_ONLY to give an
# intermittent failure several chances in one run, so each
# iteration gets its own log, numbered by its position. Keyed by
# name alone, the last run overwrote the others and the report
# printed a PASSING log under "=== failing ===" -- measured on
# 192.168.15.95, 2026-09-25, probe-cix-testreport@34-1, where
# test_pkg_build_log ran five times, failed twice, and both
# failing sections showed the fifth run's passing output (cix#519).
#
TESTREPORT_TIMEOUT ?= 300
# Lines of each failing test's log to print. 12 keeps a full run readable;
# raise it to diagnose one test.
TESTREPORT_TAIL ?= 12
# Run only these tests (names, e.g. "test_pkg test_harness"). Empty runs all.
TESTREPORT_ONLY ?=
.PHONY: testreport
testreport: all
	@mkdir -p $(BUILD)/testreport; \
	total=0; all=""; passed=""; failed=""; hung=""; \
	for t in $(if $(TESTREPORT_ONLY),$(addprefix $(BUILD)/,$(TESTREPORT_ONLY)),$(BUILD)/test_*); do \
		[ -x "$$t" ] || continue; \
		n=$$(basename $$t); total=$$((total + 1)); \
		log=$(BUILD)/testreport/$$n.$$total.log; all="$$all $$n:$$total"; \
		if timeout $(TESTREPORT_TIMEOUT) ./$$t >$$log 2>&1; then \
			passed="$$passed $$n"; printf '  %-34s PASS\n' "$$n"; \
		else \
			rc=$$?; \
			if [ $$rc -eq 124 ]; then hung="$$hung $$n:$$total"; printf '  %-34s TIMEOUT\n' "$$n"; \
			else failed="$$failed $$n:$$total"; printf '  %-34s FAIL (exit %s)\n' "$$n" "$$rc"; fi; \
		fi; \
		set -- $$(df -Pk /run | tail -n 1); printf '  %-34s /run holds %s KiB\n' '' "$$3"; \
	done; \
	echo; if [ -n "$(TESTREPORT_ONLY)" ]; then \
		echo "=== every run (TESTREPORT_ONLY named them, so all of them) ==="; show="$$all"; \
	else echo "=== failing ==="; show="$$failed"; fi; \
	for e in $$show; do n=$${e%:*}; i=$${e#*:}; echo "--- $$n (run $$i)"; tail -n $(TESTREPORT_TAIL) $(BUILD)/testreport/$$n.$$i.log | sed 's/^/    /'; done; \
	echo; echo "=== timed out ==="; \
	for e in $$hung; do n=$${e%:*}; i=$${e#*:}; echo "--- $$n (run $$i)"; tail -n $(TESTREPORT_TAIL) $(BUILD)/testreport/$$n.$$i.log | sed 's/^/    /'; done; \
	echo; echo "=== summary ==="; \
	echo "  total    : $$total"; \
	echo "  passed   : $$(echo $$passed | wc -w)"; \
	echo "  failed   : $$(echo $$failed | wc -w)"; \
	echo "  timed out: $$(echo $$hung | wc -w)$${hung:+ ($$hung )}"; \
	echo "TESTREPORT: DONE"

.PHONY: all clean aggressive

all: $(BUILD)/cix-init $(BUILD)/test_toolchain $(BUILD)/test_volumebackup $(BUILD)/test_cert_renewal $(BUILD)/test_harness $(BUILD)/harness_child $(BUILD)/test_container_pty $(BUILD)/pty_child $(BUILD)/cixd $(BUILD)/test_daemon $(BUILD)/daemon_child $(BUILD)/cixctl $(BUILD)/test_cli $(BUILD)/test_web $(BUILD)/test_slow_client $(BUILD)/test_rtnetlink $(BUILD)/test_container_net $(BUILD)/test_netname_record $(BUILD)/net_child $(BUILD)/net_connect $(BUILD)/test_daemon_net $(BUILD)/test_networks $(BUILD)/test_network_interfaces $(BUILD)/test_images $(BUILD)/test_container_restart $(BUILD)/test_container_files $(BUILD)/tcp_listen_child $(BUILD)/test_dns $(BUILD)/test_ntp $(BUILD)/test_ldap $(BUILD)/test_pki $(BUILD)/test_pkg $(BUILD)/mkbootroot $(BUILD)/test_boot $(BUILD)/test_boot_ab $(BUILD)/cix-install $(BUILD)/cix-recover $(BUILD)/test_dual_console $(BUILD)/dual_console_child $(BUILD)/console_term_child $(BUILD)/console_input_child $(BUILD)/mkinstalleriso $(BUILD)/test_installer $(BUILD)/test_devices $(BUILD)/dev_child $(BUILD)/test_daemon_devices $(BUILD)/test_system_update $(BUILD)/test_boot_update $(BUILD)/test_system_backup $(BUILD)/test_console_shell $(BUILD)/test_console_pki_bootstrap $(BUILD)/test_console_exec $(BUILD)/test_container_lifecycle $(BUILD)/output_child $(BUILD)/stats_child $(BUILD)/ticker_child $(BUILD)/test_container_stats $(BUILD)/test_handover $(BUILD)/test_disk_quota $(BUILD)/test_diskpart $(BUILD)/test_toolcapture $(BUILD)/test_ldaptoken $(BUILD)/test_shellwords $(BUILD)/test_sysctl $(BUILD)/test_kmod $(BUILD)/test_kmod_build $(BUILD)/test_routes $(BUILD)/test_management_address $(BUILD)/test_pkg_build_log $(BUILD)/test_pkg_concurrent_stress $(BUILD)/test_pkg_sync $(BUILD)/test_pkg_cache $(BUILD)/test_image_recipe $(BUILD)/test_deployment $(BUILD)/test_rolling_restart $(BUILD)/syslog_recv_child $(BUILD)/test_syslogfwd $(BUILD)/test_hostproc $(BUILD)/test_tls_throttle $(BUILD)/test_https_chain $(BUILD)/test_layout_upgrade $(BUILD)/test_treecopy $(BUILD)/test_logread $(BUILD)/test_storage_placement $(BUILD)/test_backup_config $(BUILD)/test_container_dns_servers $(BUILD)/test_hostauth $(BUILD)/test_device_hotplug $(BUILD)/test_headroom $(BUILD)/test_port_handoff $(BUILD)/handoff_child $(BUILD)/test_container_stdio $(BUILD)/stdio_child $(BUILD)/test_subid $(BUILD)/test_volume $(BUILD)/volume_child $(BUILD)/test_userns_run $(BUILD)/run_child $(BUILD)/test_factory_reset $(BUILD)/test_config_roundtrip $(BUILD)/test_boot_console $(BUILD)/test_signing_keys $(BUILD)/test_stallwatch $(BUILD)/test_stallwatch_steps $(BUILD)/test_logread_live $(BUILD)/test_kernelpolicy $(BUILD)/test_dhcp $(BUILD)/test_artifact_export $(BUILD)/test_esp $(BUILD)/test_btrfs $(BUILD)/test_direct_rootfs $(BUILD)/test_childdiag $(BUILD)/test_bzimage $(BUILD)/apigen $(BUILD)/test_apigen $(BUILD)/test_apiroute $(BUILD)/test_api_surfaces $(BUILD)/test_apishape $(BUILD)/test_events $(BUILD)/test_docindex $(BUILD)/test_web_vt $(BUILD)/test_web_palette $(BUILD)/test_web_syntax $(BUILD)/test_web_form $(BUILD)/test_secrets $(BUILD)/test_curl_guards $(BUILD)/test_timebounds $(BUILD)/test_procfuse $(BUILD)/test_lint $(BUILD)/test_naming $(BUILD)/test_announce $(BUILD)/test_events_drift $(BUILD)/test_disksnap $(BUILD)/test_scrub $(BUILD)/test_recipe_docs $(BUILD)/test_pkicrypto $(BUILD)/test_trustanchor $(BUILD)/test_forgecommit $(BUILD)/test_pkgsource $(BUILD)/test_pkgrepo $(BUILD)/test_catalogue $(BUILD)/test_srcfeed $(BUILD)/test_srcrecord $(BUILD)/test_srctrust $(BUILD)/test_pkgbad $(BUILD)/test_upstreamkeys $(BUILD)/test_versioning $(BUILD)/test_http_put $(BUILD)/test_osrelease $(BUILD)/test_json $(BUILD)/test_jsondiff $(BUILD)/test_cbsrecipe $(BUILD)/test_cbstext $(BUILD)/test_cbsevents $(BUILD)/test_devicestate $(BUILD)/test_devicegrant $(BUILD)/test_kmodpolicy $(BUILD)/test_mcp $(BUILD)/test_mcp_exposure $(BUILD)/test_cgroup_pressure $(BUILD)/test_mcp_gateway $(BUILD)/test_devicematch $(BUILD)/test_nsswitch $(BUILD)/test_nicreport $(BUILD)/test_mkinstalleriso_args $(BUILD)/test_controlplane_programs $(BUILD)/test_blocking_waits $(BUILD)/test_startup_steps $(BUILD)/test_hostroll_verdict $(BUILD)/test_route_verdict $(BUILD)/test_rootslot_verdict $(BUILD)/test_rootslot $(BUILD)/test_firmware $(BUILD)/test_fwacquire_verdict $(BUILD)/test_modeswitch $(BUILD)/test_dhcprelay $(BUILD)/test_dhcpdconf $(BUILD)/test_handover_record $(BUILD)/test_rootswitch $(BUILD)/test_listenbind $(BUILD)/test_bootorder $(BUILD)/test_daemon_config $(BUILD)/test_pkg_finalize $(BUILD)/test_fresh_output_dir $(BUILD)/test_datadir $(BUILD)/test_rootfsdiff $(BUILD)/test_elfcheck $(BUILD)/test_elfcheck_gcc $(BUILD)/test_releasekey $(BUILD)/test_aggressive $(BUILD)/cix-boot.efi $(BUILD)/cix-xorriso

$(BUILD):
	mkdir -p $(BUILD)

# Regenerated on every `make` invocation (.PHONY, not a real file dependency)
# so cixd always reports the commit it was actually built from -- a stale
# version string would be worse than none, and this project has no other
# build-system layer (Makefile shelling out to git here is the one place
# that happens; the actual C compilation stays TCC-only per CLAUDE.md).
#
# THE VERSION SCHEME (ADR-0312, amended by ADR-0423): a release is
# `<version>-<release>`, the version is 0.3.0, and the release counts
# within it. `0.3.0-1`, then `0.3.0-2`; it restarts at 1 only when the
# owner moves the version. ONE STRING EVERYWHERE -- the git tag,
# CIX_VERSION, CIX_BUILD_VERSION, the recipe identity (`version "0.3.0"`
# + `release 1`) and the artifact name are all spelled identically,
# with NO `v` prefix. The recipe passes `CIX_VERSION=${version}-${release}`
# for exactly that reason: `${version}` alone would report 0.3.0 for
# every release in the 0.3.0 line and make two builds indistinguishable.
#
# Cix is pre-1.0 and the leading 0 says so. The scheme this replaced
# (`v2.57.358`) claimed two major generations of stable interface that
# never existed; it was never written down anywhere, which is how it
# drifted there. $(BUILD)/test_versioning gates the shape, because a
# convention in prose does not hold -- the same reason test_naming
# gates the CBS name.
#
# CIX_VERSION (optional make variable): an on-box hostbuild compiles from
# a Gitea archive tarball with no .git directory at all, so `git describe`
# there can only ever fail -- every self-hosted build used to report
# "unknown" (user-reported: `cixctl boot` on a freshly-deployed box gave
# no way to tell WHICH build was running beyond its timestamp). The recipe
# already knows the exact tag it fetched (its own pkg_version), so it
# passes it explicitly (`make CIX_VERSION=0.3.0-1 ...`, the cix recipe);
# git describe stays the dev-tree default, "unknown" the last resort.
ifeq ($(strip $(CIX_VERSION)),)
VERSION_CMD = git -C $(CURDIR) describe --tags --always --dirty 2>/dev/null || echo unknown
else
VERSION_CMD = echo '$(CIX_VERSION)'
endif

.PHONY: $(BUILD)/version.h
$(BUILD)/version.h: | $(BUILD)
	@printf '#ifndef CIX_VERSION_H\n#define CIX_VERSION_H\n#define CIX_BUILD_VERSION "%s"\n#define CIX_BUILD_TIME "%s"\n#endif\n' \
		"$$($(VERSION_CMD))" \
		"$$(date -u +%Y-%m-%dT%H:%M:%SZ)" > $@

$(BUILD)/test_toolchain: test/test_toolchain.c | $(BUILD)
	$(CC) $(CFLAGS) $< -o $@

$(BUILD)/test_cgroup_pressure: test/test_cgroup_pressure.c daemon/src/json.c daemon/include/pressure_json.h $(LIB_SRCS) | $(BUILD)
	$(CC) $(DAEMON_CFLAGS) $(filter %.c,$^) -o $@

$(BUILD)/test_harness: test/test_harness.c test/test_image_fixture.c $(LIB_SRCS) | $(BUILD)
	$(CC) $(CFLAGS) $^ -o $@

$(BUILD)/harness_child: test/harness_child.c | $(BUILD)
	$(CC) $(CFLAGS) $< -o $@

$(BUILD)/test_container_pty: test/test_container_pty.c test/test_image_fixture.c $(LIB_SRCS) | $(BUILD)
	$(CC) $(CFLAGS) $^ -o $@

$(BUILD)/pty_child: test/pty_child.c | $(BUILD)
	$(CC) $(CFLAGS) $< -o $@

$(BUILD)/cixd: daemon/src/main.c $(DAEMON_SRCS) $(LIB_SRCS) test/test_image_fixture.c $(BUILD)/version.h $(BUILD)/generated/api_routes.h $(BUILD)/generated/cix_api.h $(BUILD)/generated/events_slots.h $(BUILD)/generated/events_table.h $(BUILD)/generated/permissions.h $(BUILD)/generated/config_sections.h $(BUILD)/generated/pkg_finalize.h $(BUILD)/generated/catalogue_key.h $(BUILD)/generated/mcp_tools.h web/api.js | $(BUILD)
	$(CC) $(DAEMON_CFLAGS) daemon/src/main.c $(DAEMON_SRCS) $(LIB_SRCS) test/test_image_fixture.c -lssl -lcrypto -larchive -lcurl -o $@

$(BUILD)/test_daemon: test/test_daemon.c test/test_image_fixture.c test/test_drift.c $(CLIENT_SRCS) | $(BUILD)
	$(CC) $(CLIENT_CFLAGS) $^ -o $@

$(BUILD)/daemon_child: test/daemon_child.c | $(BUILD)
	$(CC) $(CFLAGS) $< -o $@

$(BUILD)/cixctl: cli/src/main.c cli/src/pressure.h cli/src/opexec.h cli/src/genfamilies.h cli/src/cmdtree.h cli/src/usage.h client/src/console.c client/src/tlsclient.c client/src/shellwords.c $(CLIENT_SRCS) $(BUILD)/generated/cix_api.h $(BUILD)/generated/cli_ops.h $(BUILD)/version.h | $(BUILD)
	$(CC) $(CLIENT_CFLAGS) -I$(BUILD) cli/src/main.c client/src/console.c client/src/tlsclient.c client/src/shellwords.c $(CLIENT_SRCS) -lssl -lcrypto -o $@

$(BUILD)/test_cli: test/test_cli.c cli/src/pressure.h test/test_image_fixture.c test/test_drift.c $(CLIENT_SRCS) | $(BUILD)
	$(CC) $(CLIENT_CFLAGS) $(filter %.c,$^) -o $@

$(BUILD)/test_web: test/test_web.c test/test_image_fixture.c test/test_drift.c client/src/httpclient.c daemon/src/json.c | $(BUILD)
	$(CC) $(CLIENT_CFLAGS) $^ -o $@

$(BUILD)/test_slow_client: test/test_slow_client.c test/test_image_fixture.c client/src/httpclient.c daemon/src/json.c | $(BUILD)
	$(CC) $(CLIENT_CFLAGS) $^ -o $@

$(BUILD)/test_rtnetlink: test/test_rtnetlink.c $(NETPLANE_SRCS) src/ns_create.c | $(BUILD)
	$(CC) $(NETPLANE_CFLAGS) $^ -o $@

$(BUILD)/net_child: test/net_child.c | $(BUILD)
	$(CC) $(CFLAGS) $< -o $@

$(BUILD)/net_connect: test/net_connect.c | $(BUILD)
	$(CC) $(CFLAGS) $< -o $@

$(BUILD)/test_container_net: test/test_container_net.c test/test_image_fixture.c $(LIB_SRCS) | $(BUILD)
	$(CC) $(CFLAGS) $^ -o $@

# #757: the veth-name records between cixd and a container's child. Pure
# pipe I/O, no privileges, so it gates every release.
$(BUILD)/test_netname_record: test/test_netname_record.c $(LIB_SRCS) | $(BUILD)
	$(CC) $(CFLAGS) $^ -o $@

$(BUILD)/test_daemon_net: test/test_daemon_net.c test/test_image_fixture.c test/test_drift.c test/test_cleanup.c $(CLIENT_SRCS) | $(BUILD)
	$(CC) $(CLIENT_CFLAGS) $^ -o $@

$(BUILD)/test_networks: test/test_networks.c test/test_image_fixture.c test/test_drift.c $(CLIENT_SRCS) | $(BUILD)
	$(CC) $(CLIENT_CFLAGS) $^ -o $@

$(BUILD)/test_network_interfaces: test/test_network_interfaces.c test/test_image_fixture.c test/test_drift.c $(CLIENT_SRCS) $(NETPLANE_SRCS) | $(BUILD)
	$(CC) $(CLIENT_CFLAGS) $^ -o $@

$(BUILD)/test_images: test/test_images.c test/test_image_fixture.c test/test_drift.c $(CLIENT_SRCS) | $(BUILD)
	$(CC) $(CLIENT_CFLAGS) $^ -o $@

$(BUILD)/test_esp: test/test_esp.c test/test_image_fixture.c daemon/src/esp.c daemon/src/persist.c $(CLIENT_SRCS) | $(BUILD)
	$(CC) $(CLIENT_CFLAGS) -Idaemon/include $^ -o $@

$(BUILD)/test_artifact_export: test/test_artifact_export.c test/test_image_fixture.c test/test_drift.c $(CLIENT_SRCS) | $(BUILD)
	$(CC) $(CLIENT_CFLAGS) $^ -o $@

$(BUILD)/test_childdiag: test/test_childdiag.c daemon/src/childdiag.c | $(BUILD)
	$(CC) $(CFLAGS) -Idaemon/include $^ -o $@

$(BUILD)/test_bzimage: test/test_bzimage.c daemon/src/bzimage.c | $(BUILD)
	$(CC) $(CFLAGS) -Idaemon/include $^ -o $@

$(BUILD)/test_container_restart: test/test_container_restart.c test/test_image_fixture.c test/test_drift.c test/test_cleanup.c $(CLIENT_SRCS) | $(BUILD)
	$(CC) $(CLIENT_CFLAGS) $^ -o $@

$(BUILD)/output_child: test/output_child.c | $(BUILD)
	$(CC) $(CFLAGS) $< -o $@

$(BUILD)/test_container_lifecycle: test/test_container_lifecycle.c test/test_image_fixture.c test/test_drift.c $(CLIENT_SRCS) | $(BUILD)
	$(CC) $(CLIENT_CFLAGS) $^ -o $@

$(BUILD)/test_disk_quota: test/test_disk_quota.c test/test_image_fixture.c test/test_drift.c src/btrfs.c $(CLIENT_SRCS) | $(BUILD)
	$(CC) $(CLIENT_CFLAGS) $^ -o $@

$(BUILD)/test_osrelease: test/test_osrelease.c daemon/src/osrelease.c | $(BUILD)
	$(CC) $(CFLAGS) -Idaemon/include $^ -o $@

#
# -lquickjs -lm and nothing else. Each omission is deliberate.
#
# No -ldl: quickjs 2026-06-04-2 drops quickjs-libc.o, the only member
# that wanted dlopen. cix-builder's glibc ships libdl.so.2 with no
# libdl.so linker stub and no libdl.a, so -ldl fails there with
# "library 'dl' not found" even though the symbols are in libc.so.6 --
# measured on 192.168.15.95, 2026-09-17, as the v2.57.191 build failure.
#
# No -lgcc: quickjs 2026-06-04-3 builds with -U__SIZEOF_INT128__, so
# gcc emits no __udivti3/__udivmodti4 for its bigint limbs. Measured
# 2026-09-17: nm over every archive in tcc-0.9.28rc-29 finds no
# TImode symbol, so nothing tcc links could supply them. The link
# was never observed to fail on one -- v2.57.191 died earlier, at
# -ldl -- so that is reasoning from the measurement, not a failure
# anyone saw.
#
# No -lpthread: quickjs.o's pthread_cond_*/mutex_* references resolve
# out of libc.so.6, which has carried them since glibc 2.34.
#
$(BUILD)/test_web_syntax: test/test_web_syntax.c | $(BUILD)
	$(CC) $(CFLAGS) test/test_web_syntax.c -lquickjs -lm -o $@

# test_web_form RUNS web/form.js rather than only parsing it (#595),
# which needs the same quickjs link test_web_syntax uses.
$(BUILD)/test_web_form: test/test_web_form.c | $(BUILD)
	$(CC) $(CFLAGS) test/test_web_form.c -lquickjs -lm -o $@

#
# ADR-0296 (#478): pure logic over the two nsswitch.conf variants --
# no daemon, no filesystem -- so it runs in a build container and is
# in SELFTESTS. It gates the convergence decision, which no runtime
# test can reach: a successful package install needs a real build
# container, which is the one thing a build container cannot make.
#
$(BUILD)/test_nsswitch: test/test_nsswitch.c daemon/src/nsswitch.c | $(BUILD)
	$(CC) $(CFLAGS) -Idaemon/include $^ -o $@

$(BUILD)/test_json: test/test_json.c daemon/src/json.c | $(BUILD)
	$(CC) $(CFLAGS) -Idaemon/include $^ -o $@

$(BUILD)/test_cbstext: test/test_cbstext.c daemon/src/cbstext.c | $(BUILD)
	$(CC) $(DAEMON_CFLAGS) $^ -o $@

$(BUILD)/test_cbsrecipe: test/test_cbsrecipe.c daemon/src/cbsrecipe.c daemon/src/json.c | $(BUILD)
	$(CC) $(CFLAGS) -Idaemon/include $^ -o $@

$(BUILD)/test_cbsevents: test/test_cbsevents.c daemon/src/cbsevents.c daemon/src/json.c | $(BUILD)
	$(CC) $(CFLAGS) -Idaemon/include $^ -o $@

$(BUILD)/test_devicestate: test/test_devicestate.c daemon/src/devicestate.c daemon/src/json.c | $(BUILD)
	$(CC) $(CFLAGS) -Idaemon/include $^ -o $@
# #793: how a running container's grants become records and claims, and how
# a mac mapping then resolves against them. Pure, so it runs in a build
# container: the builder (devicegrantbuild.c), the verdict and the matcher.
$(BUILD)/test_devicegrant: test/test_devicegrant.c daemon/src/devicegrantbuild.c daemon/src/devicematch.c daemon/src/devicestate.c daemon/src/json.c | $(BUILD)
	$(CC) $(CFLAGS) -Idaemon/include $^ -o $@
# ADR-0348: the verdict is pure, so it is tested on supplied inputs. kmod.c
# comes along for kmod_name_is_valid(), persist.c for the store's file.
$(BUILD)/test_kmodpolicy: test/test_kmodpolicy.c daemon/src/kmodpolicy.c daemon/src/kmod.c daemon/src/elfcheck.c daemon/src/persist.c daemon/src/json.c | $(BUILD)
	$(CC) $(CFLAGS) -Idaemon/include $^ -o $@
# ADR-0368: the MCP protocol over the generated tool table, against stubs
# of the daemon's two callbacks; persist.c for the switch's file.
$(BUILD)/test_mcp: test/test_mcp.c daemon/src/mcp.c daemon/src/persist.c daemon/src/json.c daemon/src/base64.c $(BUILD)/generated/mcp_tools.h | $(BUILD)
	$(CC) $(DAEMON_CFLAGS) $(filter %.c,$^) -lcrypto -o $@
# ADR-0368: every tool's handler answers in-process -- read from the
# daemon's source, against the generated tool table.
$(BUILD)/test_mcp_exposure: test/test_mcp_exposure.c $(BUILD)/generated/mcp_tools.h | $(BUILD)
	$(CC) $(DAEMON_CFLAGS) $(filter %.c,$^) -o $@
$(BUILD)/test_devicematch: test/test_devicematch.c daemon/src/devicematch.c daemon/src/devicestate.c daemon/src/json.c | $(BUILD)
	$(CC) $(CFLAGS) -Idaemon/include $^ -o $@

$(BUILD)/test_jsondiff: test/test_jsondiff.c daemon/src/jsondiff.c daemon/src/json.c | $(BUILD)
	$(CC) $(CFLAGS) -Idaemon/include $^ -o $@

$(BUILD)/test_partlabel: test/test_partlabel.c daemon/src/partlabel.c | $(BUILD)
	$(CC) $(CFLAGS) -Idaemon/include $^ -o $@

$(BUILD)/test_ldaptoken: test/test_ldaptoken.c daemon/src/ldaptoken.c | $(BUILD)
	$(CC) $(CFLAGS) -Idaemon/include $^ -o $@

$(BUILD)/test_shellwords: test/test_shellwords.c client/src/shellwords.c | $(BUILD)
	$(CC) $(CFLAGS) -Iclient/include $^ -o $@

$(BUILD)/test_toolcapture: test/test_toolcapture.c test/test_image_fixture.c daemon/src/disk.c daemon/src/diskpart.c daemon/src/diskrole.c daemon/src/partlabel.c daemon/src/persist.c $(CLIENT_SRCS) | $(BUILD)
	$(CC) $(CLIENT_CFLAGS) $^ -o $@

$(BUILD)/test_diskpart: test/test_diskpart.c test/test_image_fixture.c daemon/src/disk.c daemon/src/diskpart.c daemon/src/diskrole.c daemon/src/partlabel.c daemon/src/persist.c $(CLIENT_SRCS) | $(BUILD)
	$(CC) $(CLIENT_CFLAGS) $^ -o $@

# #745: the storage-role table's rules, with no block device.
$(BUILD)/test_diskrole: test/test_diskrole.c daemon/src/disk.c daemon/src/diskpart.c daemon/src/diskrole.c daemon/src/partlabel.c daemon/src/persist.c $(CLIENT_SRCS) | $(BUILD)
	$(CC) $(CLIENT_CFLAGS) $^ -o $@

$(BUILD)/test_apishape: test/test_apishape.c test/test_image_fixture.c test/test_drift.c $(CLIENT_SRCS) $(BUILD)/generated/api_shapes.h | $(BUILD)
	$(CC) $(CLIENT_CFLAGS) -I$(BUILD) $(filter %.c,$^) -o $@

$(BUILD)/test_sysctl: test/test_sysctl.c test/test_image_fixture.c test/test_drift.c $(CLIENT_SRCS) | $(BUILD)
	$(CC) $(CLIENT_CFLAGS) $^ -o $@
# ADR-0368: the MCP gateway against a real cixd -- writes through it
# announce and audit as a REST write does.
$(BUILD)/test_mcp_gateway: test/test_mcp_gateway.c test/test_image_fixture.c test/test_drift.c $(CLIENT_SRCS) $(BUILD)/generated/mcp_tools.h | $(BUILD)
	$(CC) $(CLIENT_CFLAGS) -I$(BUILD) $(filter %.c,$^) -o $@

$(BUILD)/test_kmod: test/test_kmod.c test/test_image_fixture.c test/test_drift.c $(CLIENT_SRCS) | $(BUILD)
	$(CC) $(CLIENT_CFLAGS) $^ -o $@

$(BUILD)/test_kmod_build: test/test_kmod_build.c test/test_image_fixture.c test/test_drift.c test/test_image_fixture_host.c test/test_floor.c $(CLIENT_SRCS) | $(BUILD)
	$(CC) $(CLIENT_CFLAGS) $^ -o $@

$(BUILD)/test_device_hotplug: test/test_device_hotplug.c test/test_image_fixture.c test/test_drift.c $(CLIENT_SRCS) | $(BUILD)
	$(CC) $(CLIENT_CFLAGS) $^ -o $@

$(BUILD)/test_container_stdio: test/test_container_stdio.c test/test_image_fixture.c test/test_drift.c $(CLIENT_SRCS) | $(BUILD)
	$(CC) $(CLIENT_CFLAGS) $^ -o $@

$(BUILD)/test_port_handoff: test/test_port_handoff.c test/test_image_fixture.c test/test_drift.c $(CLIENT_SRCS) | $(BUILD)
	$(CC) $(CLIENT_CFLAGS) $^ -o $@

$(BUILD)/test_headroom: test/test_headroom.c daemon/src/headroom.c test/test_image_fixture.c test/test_drift.c $(CLIENT_SRCS) | $(BUILD)
	$(CC) $(CLIENT_CFLAGS) $^ -o $@

$(BUILD)/test_storage_placement: test/test_storage_placement.c test/test_image_fixture.c test/test_drift.c $(CLIENT_SRCS) | $(BUILD)
	$(CC) $(CLIENT_CFLAGS) $^ -o $@

$(BUILD)/test_backup_config: test/test_backup_config.c test/test_image_fixture.c test/test_drift.c $(CLIENT_SRCS) | $(BUILD)
	$(CC) $(CLIENT_CFLAGS) $^ -o $@

$(BUILD)/test_boot_console: test/test_boot_console.c test/test_image_fixture.c $(CLIENT_SRCS) | $(BUILD)
	$(CC) $(CLIENT_CFLAGS) $^ -o $@

$(BUILD)/test_signing_keys: test/test_signing_keys.c test/test_image_fixture.c test/test_drift.c $(CLIENT_SRCS) | $(BUILD)
	$(CC) $(CLIENT_CFLAGS) $^ -o $@

$(BUILD)/test_stallwatch: test/test_stallwatch.c test/test_image_fixture.c test/test_drift.c $(CLIENT_SRCS) | $(BUILD)
	$(CC) $(CLIENT_CFLAGS) $^ -o $@

# #619: a slow handler names its slowest step -- stallwatch.c driven
# directly, as the loop drives it, with no daemon.
$(BUILD)/test_stallwatch_steps: test/test_stallwatch_steps.c daemon/src/stallwatch.c daemon/src/headroom.c daemon/src/proctitle.c daemon/src/json.c | $(BUILD)
	$(CC) $(CFLAGS) -Idaemon/include $^ -o $@

# ADR-0342 (#612): a filtered log read leaves the event loop free.
$(BUILD)/test_logread_live: test/test_logread_live.c test/test_image_fixture.c test/test_drift.c $(CLIENT_SRCS) | $(BUILD)
	$(CC) $(CLIENT_CFLAGS) $^ -o $@

$(BUILD)/test_container_dns_servers: test/test_container_dns_servers.c test/test_image_fixture.c test/test_drift.c $(CLIENT_SRCS) | $(BUILD)
	$(CC) $(CLIENT_CFLAGS) $^ -o $@

$(BUILD)/test_hostauth: test/test_hostauth.c test/test_image_fixture.c test/test_drift.c daemon/src/base64.c $(CLIENT_SRCS) | $(BUILD)
	$(CC) $(CLIENT_CFLAGS) $^ -lcrypto -o $@

$(BUILD)/test_btrfs: test/test_btrfs.c src/btrfs.c | $(BUILD)
	$(CC) $(CFLAGS) -Iinclude $^ -o $@

$(BUILD)/test_subid: test/test_subid.c daemon/src/subid.c daemon/src/persist.c daemon/src/json.c | $(BUILD)
	$(CC) $(DAEMON_CFLAGS) $^ -o $@

$(BUILD)/test_dhcp: test/test_dhcp.c test/test_image_fixture.c test/test_drift.c test/test_cleanup.c client/src/httpclient.c daemon/src/json.c | $(BUILD)
	$(CC) $(DAEMON_CFLAGS) -Iclient/include $^ -o $@

$(BUILD)/test_kernelpolicy: test/test_kernelpolicy.c daemon/src/kernelpolicy.c daemon/src/persist.c daemon/src/json.c | $(BUILD)
	$(CC) $(DAEMON_CFLAGS) $^ -o $@

$(BUILD)/test_routes: test/test_routes.c test/test_image_fixture.c test/test_drift.c $(CLIENT_SRCS) | $(BUILD)
	$(CC) $(CLIENT_CFLAGS) $^ -o $@

$(BUILD)/test_management_address: test/test_management_address.c test/test_image_fixture.c test/test_drift.c $(CLIENT_SRCS) $(NETPLANE_SRCS) | $(BUILD)
	$(CC) $(CLIENT_CFLAGS) $^ -o $@

$(BUILD)/test_console_exec: test/test_console_exec.c test/test_ws.c test/test_image_fixture.c test/test_drift.c $(CLIENT_SRCS) | $(BUILD)
	$(CC) $(CLIENT_CFLAGS) $^ -o $@

$(BUILD)/test_aggressive: test/test_aggressive.c test/test_image_fixture.c $(CLIENT_SRCS) | $(BUILD)
	$(CC) $(CLIENT_CFLAGS) $^ -o $@

$(BUILD)/test_direct_rootfs: test/test_direct_rootfs.c test/test_image_fixture.c test/test_drift.c $(CLIENT_SRCS) | $(BUILD)
	$(CC) $(CLIENT_CFLAGS) $^ -o $@

$(BUILD)/test_container_files: test/test_container_files.c test/test_image_fixture.c test/test_drift.c $(CLIENT_SRCS) | $(BUILD)
	$(CC) $(CLIENT_CFLAGS) $^ -o $@

$(BUILD)/volume_child: test/volume_child.c | $(BUILD)
	$(CC) $(CFLAGS) $< -o $@

$(BUILD)/test_userns_run: test/test_userns_run.c test/test_image_fixture.c test/test_drift.c $(CLIENT_SRCS) | $(BUILD)
	$(CC) $(CLIENT_CFLAGS) $^ -o $@

$(BUILD)/run_child: test/run_child.c | $(BUILD)
	$(CC) $(CFLAGS) $< -o $@

$(BUILD)/test_factory_reset: test/test_factory_reset.c test/test_image_fixture.c test/test_drift.c $(CLIENT_SRCS) | $(BUILD)
	$(CC) $(CLIENT_CFLAGS) $^ -o $@

$(BUILD)/test_config_roundtrip: test/test_config_roundtrip.c test/test_image_fixture.c test/test_drift.c $(CLIENT_SRCS) $(BUILD)/generated/config_sections.h | $(BUILD)
	$(CC) $(CLIENT_CFLAGS) -I$(BUILD) $(filter %.c,$^) -o $@

$(BUILD)/test_volume: test/test_volume.c test/test_image_fixture.c test/test_drift.c $(CLIENT_SRCS) | $(BUILD)
	$(CC) $(CLIENT_CFLAGS) $^ -o $@

$(BUILD)/test_system_backup: test/test_system_backup.c test/test_image_fixture.c test/test_drift.c daemon/src/persist.c $(CLIENT_SRCS) | $(BUILD)
	$(CC) $(CLIENT_CFLAGS) $^ -o $@

$(BUILD)/test_system_update: test/test_system_update.c test/test_image_fixture.c test/test_drift.c $(CLIENT_SRCS) | $(BUILD)
	$(CC) $(CLIENT_CFLAGS) $^ -o $@

$(BUILD)/stdio_child: test/stdio_child.c | $(BUILD)
	$(CC) $(CFLAGS) $^ -o $@

$(BUILD)/handoff_child: test/handoff_child.c | $(BUILD)
	$(CC) $(CFLAGS) $< -o $@

$(BUILD)/tcp_listen_child: test/tcp_listen_child.c | $(BUILD)
	$(CC) $(CFLAGS) $< -o $@

$(BUILD)/dev_child: test/dev_child.c | $(BUILD)
	$(CC) $(CFLAGS) $< -o $@

$(BUILD)/stats_child: test/stats_child.c | $(BUILD)
	$(CC) $(CFLAGS) $< -o $@

$(BUILD)/test_container_stats: test/test_container_stats.c test/test_image_fixture.c test/test_drift.c $(CLIENT_SRCS) | $(BUILD)
	$(CC) $(CLIENT_CFLAGS) $^ -o $@

$(BUILD)/ticker_child: test/ticker_child.c | $(BUILD)
	$(CC) $(CFLAGS) $< -o $@

$(BUILD)/test_handover: test/test_handover.c test/test_image_fixture.c test/test_drift.c daemon/src/handover.c daemon/src/persist.c $(CLIENT_SRCS) | $(BUILD)
	$(CC) $(CLIENT_CFLAGS) $^ -o $@

$(BUILD)/test_devices: test/test_devices.c test/test_image_fixture.c $(LIB_SRCS) | $(BUILD)
	$(CC) $(CFLAGS) $^ -o $@

$(BUILD)/test_daemon_devices: test/test_daemon_devices.c test/test_image_fixture.c $(CLIENT_SRCS) $(NETPLANE_SRCS) | $(BUILD)
	$(CC) $(CLIENT_CFLAGS) $^ -o $@

$(BUILD)/test_dns: test/test_dns.c test/test_image_fixture.c test/test_cleanup.c daemon/src/elfcheck.c $(CLIENT_SRCS) | $(BUILD)
	$(CC) $(CLIENT_CFLAGS) $^ -o $@

$(BUILD)/test_ntp: test/test_ntp.c test/test_image_fixture.c test/test_drift.c $(CLIENT_SRCS) | $(BUILD)
	$(CC) $(CLIENT_CFLAGS) $^ -o $@

$(BUILD)/test_ldap: test/test_ldap.c test/test_image_fixture.c test/test_drift.c $(CLIENT_SRCS) | $(BUILD)
	$(CC) $(CLIENT_CFLAGS) $^ -o $@

$(BUILD)/test_pki: test/test_pki.c test/test_image_fixture.c test/test_drift.c $(CLIENT_SRCS) | $(BUILD)
	$(CC) $(CLIENT_CFLAGS) $^ -o $@

$(BUILD)/test_pkg: test/test_pkg.c test/test_image_fixture.c test/test_drift.c test/test_image_fixture_host.c test/test_floor.c daemon/src/base64.c $(CLIENT_SRCS) | $(BUILD)
	$(CC) $(CLIENT_CFLAGS) $^ -lcrypto -o $@

$(BUILD)/test_pkg_build_log: test/test_pkg_build_log.c test/test_ws.c test/test_image_fixture.c test/test_image_fixture_host.c test/test_floor.c $(CLIENT_SRCS) | $(BUILD)
	$(CC) $(CLIENT_CFLAGS) $^ -o $@

$(BUILD)/test_pkg_concurrent_stress: test/test_pkg_concurrent_stress.c test/test_image_fixture.c test/test_image_fixture_host.c test/test_floor.c $(CLIENT_SRCS) | $(BUILD)
	$(CC) $(CLIENT_CFLAGS) $^ -o $@

$(BUILD)/test_pkg_sync: test/test_pkg_sync.c test/test_image_fixture.c test/test_drift.c daemon/src/persist.c $(CLIENT_SRCS) | $(BUILD)
	$(CC) $(CLIENT_CFLAGS) $^ -o $@

$(BUILD)/test_pkg_cache: test/test_pkg_cache.c test/test_image_fixture.c test/test_drift.c test/test_image_fixture_host.c test/test_floor.c $(CLIENT_SRCS) | $(BUILD)
	$(CC) $(CLIENT_CFLAGS) $^ -o $@

$(BUILD)/test_image_recipe: test/test_image_recipe.c test/test_image_fixture.c test/test_drift.c $(CLIENT_SRCS) | $(BUILD)
	$(CC) $(CLIENT_CFLAGS) $^ -o $@

$(BUILD)/test_cert_renewal: test/test_cert_renewal.c test/test_image_fixture.c test/test_drift.c $(CLIENT_SRCS) | $(BUILD)
	$(CC) $(CLIENT_CFLAGS) $^ -o $@

$(BUILD)/test_deployment: test/test_deployment.c test/test_image_fixture.c test/test_drift.c test/test_cleanup.c $(CLIENT_SRCS) | $(BUILD)
	$(CC) $(CLIENT_CFLAGS) $^ -o $@

$(BUILD)/test_rolling_restart: test/test_rolling_restart.c test/test_image_fixture.c test/test_drift.c test/test_image_fixture_host.c test/test_floor.c $(CLIENT_SRCS) $(BUILD)/daemon_child | $(BUILD)
	$(CC) $(CLIENT_CFLAGS) test/test_rolling_restart.c test/test_image_fixture.c test/test_drift.c test/test_image_fixture_host.c test/test_floor.c $(CLIENT_SRCS) -o $@

$(BUILD)/syslog_recv_child: test/syslog_recv_child.c | $(BUILD)
	$(CC) $(CFLAGS) $< -o $@

$(BUILD)/test_syslogfwd: test/test_syslogfwd.c test/test_image_fixture.c test/test_drift.c $(CLIENT_SRCS) $(BUILD)/daemon_child $(BUILD)/output_child $(BUILD)/syslog_recv_child | $(BUILD)
	$(CC) $(CLIENT_CFLAGS) test/test_syslogfwd.c test/test_image_fixture.c test/test_drift.c $(CLIENT_SRCS) -o $@

$(BUILD)/test_hostproc: test/test_hostproc.c test/test_image_fixture.c test/test_drift.c $(CLIENT_SRCS) $(BUILD)/daemon_child | $(BUILD)
	$(CC) $(CLIENT_CFLAGS) test/test_hostproc.c test/test_image_fixture.c test/test_drift.c $(CLIENT_SRCS) -o $@

$(BUILD)/test_tls_throttle: test/test_tls_throttle.c test/test_image_fixture.c test/test_drift.c $(CLIENT_SRCS) | $(BUILD)
	$(CC) $(CLIENT_CFLAGS) test/test_tls_throttle.c test/test_image_fixture.c test/test_drift.c $(CLIENT_SRCS) -o $@

# ADR-0339 (#599): generations on announced reads, announcements on
# successful changes, none on refused ones -- over plain HTTP.
$(BUILD)/test_events: test/test_events.c test/test_ws.c test/test_image_fixture.c test/test_drift.c $(CLIENT_SRCS) | $(BUILD)
	$(CC) $(CLIENT_CFLAGS) test/test_events.c test/test_ws.c test/test_image_fixture.c test/test_drift.c $(CLIENT_SRCS) -o $@

$(BUILD)/test_https_chain: test/test_https_chain.c client/src/tlsclient.c test/test_image_fixture.c test/test_drift.c $(CLIENT_SRCS) | $(BUILD)
	$(CC) $(CLIENT_CFLAGS) test/test_https_chain.c test/test_image_fixture.c test/test_drift.c client/src/tlsclient.c $(CLIENT_SRCS) -lssl -lcrypto -o $@

$(BUILD)/test_layout_upgrade: test/test_layout_upgrade.c test/test_image_fixture.c test/test_drift.c $(CLIENT_SRCS) | $(BUILD)
	$(CC) $(CLIENT_CFLAGS) test/test_layout_upgrade.c test/test_image_fixture.c test/test_drift.c $(CLIENT_SRCS) -o $@

#
# ADR-0218: the API route extractor, and its own test.
#
# apigen is a BUILD TOOL -- it runs here and is never installed on a
# host, which is why it lives in tools/ rather than daemon/ or cli/.
# Everything it emits goes under $(BUILD), which .gitignore covers, so a
# generated route table is never committed and there is no "remember to
# regenerate" step: it is rebuilt from docs/api/openapi.yaml before
# anything compiles against it, the same posture $(BUILD)/version.h has.
#
# The one generated translation unit (ADR-0218): the dispatch table,
# rebuilt from the spec whenever the spec or the tool changes, consumed
# only by daemon/src/main.c.
$(BUILD)/generated/cix_api.h: docs/api/openapi.yaml $(BUILD)/apigen
	@mkdir -p $(BUILD)/generated
	$(BUILD)/apigen docs/api/openapi.yaml --emit-cli $@

# ADR-0418 stage 1: the operations cixctl exposes, their command words
# and each path parameter's value kind, consumed by cixctl's completion.
$(BUILD)/generated/cli_ops.h: docs/api/openapi.yaml $(BUILD)/apigen
	@mkdir -p $(BUILD)/generated
	$(BUILD)/apigen docs/api/openapi.yaml --emit-cli-ops $@

# The dashboard's API map (ADR-0218). Unlike the C headers this cannot
# live under $(BUILD): the file is SERVED, so it has to be in the web
# root the daemon and the cix recipe both read. The property that
# matters -- never committed -- is kept by .gitignore instead, and the
# cix recipe's own `cp -r web/*` picks it up because pkg_build() runs
# make first.
web/api.js: docs/api/openapi.yaml $(BUILD)/apigen
	$(BUILD)/apigen docs/api/openapi.yaml --emit-web $@

$(BUILD)/generated/api_routes.h: docs/api/openapi.yaml $(BUILD)/apigen
	@mkdir -p $(BUILD)/generated
	$(BUILD)/apigen docs/api/openapi.yaml --emit-routes $@

# ADR-0339 (#599): what the box announces. The slots header (EV_<op>
# constants) is safe to include anywhere a state change is made; the
# table -- each read's kind and permission, each change's stale reads --
# is included by daemon/src/events.c alone.
$(BUILD)/generated/events_slots.h: docs/api/openapi.yaml $(BUILD)/apigen
	@mkdir -p $(BUILD)/generated
	$(BUILD)/apigen docs/api/openapi.yaml --emit-events-slots $@

$(BUILD)/generated/events_table.h: docs/api/openapi.yaml $(BUILD)/apigen
	@mkdir -p $(BUILD)/generated
	$(BUILD)/apigen docs/api/openapi.yaml --emit-events-table $@

# ADR-0368: the MCP tool table, one row per x-cix-mcp: tool operation.
$(BUILD)/generated/mcp_tools.h: docs/api/openapi.yaml $(BUILD)/apigen
	@mkdir -p $(BUILD)/generated
	$(BUILD)/apigen docs/api/openapi.yaml --emit-mcp $@

# The response-shape table (#575): one entry per operation, with the keys
# its 200 JSON response declares required. ADR-0218 made the spec
# authoritative over routes; this extends the same authority to response
# bodies, which is the link cix#574 slipped through.
$(BUILD)/generated/api_shapes.h: docs/api/openapi.yaml $(BUILD)/apigen
	@mkdir -p $(BUILD)/generated
	$(BUILD)/apigen docs/api/openapi.yaml --emit-shapes $@

# ADR-0317 (#540): the closed permission vocabulary, for hostauth.c. From
# the spec's x-cix-permissions, the list apigen checks every operation's
# x-cix-permission against -- so the daemon's "every permission" has the
# same single source as the contract's.
$(BUILD)/generated/permissions.h: docs/api/openapi.yaml $(BUILD)/apigen
	@mkdir -p $(BUILD)/generated
	$(BUILD)/apigen docs/api/openapi.yaml --emit-permissions $@

# The config section vocabulary (ADR-0206). Generated from the
# ConfigDocument schema so the section list has exactly one definition:
# daemon/src/config.c expands it, so a section without a renderer, or a
# renderer without a section, is a compile error rather than a quietly
# partial document.
$(BUILD)/generated/config_sections.h: docs/api/openapi.yaml $(BUILD)/apigen
	@mkdir -p $(BUILD)/generated
	$(BUILD)/apigen docs/api/openapi.yaml --emit-config-sections $@

# ADR-0251's package-finalize policy, embedded into the daemon.
#
# The policy is authored as shell (daemon/policy/pkg-finalize.sh) so it
# is reviewable and directly runnable -- test_pkg_finalize runs that
# exact file -- and embedded here so cixd carries it and can never be
# asked to build a package without it. No build tool needed: the
# transform is escape backslashes, escape quotes, wrap each line.
# ADR-0324 step C: the owner's catalogue public key, built into cixd as the
# default for the public catalogue source. Until docs/keys/cix-catalogue.pub
# exists the key is empty and the public catalogue syncs unsigned, which is
# the state ADR-0324 records; when the file appears, $(wildcard) makes it a
# prerequisite and the next build embeds it.
$(BUILD)/generated/catalogue_key.h: $(wildcard docs/keys/cix-catalogue.pub)
	@mkdir -p $(BUILD)/generated
	@printf '/* Generated from docs/keys/cix-catalogue.pub -- do not edit. ADR-0324. */\n' > $@
	@printf 'static const char CIX_CATALOGUE_PUBLIC_KEY[] =\n' >> $@
	@if [ -f docs/keys/cix-catalogue.pub ]; then sed -e 's/\\/\\\\/g' -e 's/"/\\"/g' -e 's/^/\t"/' -e 's/$$/\\n"/' docs/keys/cix-catalogue.pub >> $@; else printf '\t""\n' >> $@; fi
	@printf ';\n' >> $@

$(BUILD)/generated/pkg_finalize.h: daemon/policy/pkg-finalize.sh
	@mkdir -p $(BUILD)/generated
	@printf '/* Generated from %s -- do not edit. See ADR-0251. */\n' $< > $@
	@printf 'static const char PKG_FINALIZE_SH[] =\n' >> $@
	@sed -e 's/\\/\\\\/g' -e 's/"/\\"/g' -e 's/^/\t"/' -e 's/$$/\\n"/' $< >> $@
	@printf ';\n' >> $@

$(BUILD)/apigen: tools/apigen.c | $(BUILD)
	$(CC) $(CFLAGS) tools/apigen.c -o $@

$(BUILD)/test_elfcheck_gcc: test/test_elfcheck_gcc.c daemon/src/elfcheck.c | $(BUILD)
	$(CC) $(CFLAGS) -Idaemon/include test/test_elfcheck_gcc.c daemon/src/elfcheck.c -o $@

# ADR-0251: runs daemon/policy/pkg-finalize.sh -- the same file the
# daemon embeds -- against synthetic DESTDIR trees. No daemon, no
# container, no binutils: strip is stubbed so the classification is
# what is asserted.
$(BUILD)/test_pkg_finalize: test/test_pkg_finalize.c daemon/policy/pkg-finalize.sh | $(BUILD)
	$(CC) $(CFLAGS) test/test_pkg_finalize.c -o $@

# ADR-0253: a build output tree is created fresh, never inherited.
# Asserts the one operation mkbootroot, mkinstalleriso and the hostbuild
# artifact harvest all depend on.
$(BUILD)/test_fresh_output_dir: test/test_fresh_output_dir.c daemon/src/persist.c | $(BUILD)
	$(CC) $(CFLAGS) -Idaemon/include test/test_fresh_output_dir.c daemon/src/persist.c -o $@

$(BUILD)/test_datadir: test/test_datadir.c daemon/src/datadir.c daemon/src/treecopy.c daemon/src/json.c | $(BUILD)
	$(CC) $(CFLAGS) -Idaemon/include test/test_datadir.c daemon/src/datadir.c daemon/src/treecopy.c daemon/src/json.c -o $@
$(BUILD)/test_volumebackup: test/test_volumebackup.c daemon/src/volumebackup.c daemon/src/treecopy.c daemon/src/persist.c daemon/src/json.c | $(BUILD)
	$(CC) $(CFLAGS) -Idaemon/include $^ -o $@

$(BUILD)/test_rootfsdiff: test/test_rootfsdiff.c daemon/src/rootfsdiff.c daemon/src/json.c $(LIB_SRCS) | $(BUILD)
	$(CC) $(CFLAGS) -Idaemon/include test/test_rootfsdiff.c daemon/src/rootfsdiff.c daemon/src/json.c $(LIB_SRCS) -o $@

# ADR-0254: OpenPGP clearsign verification. Fixtures are embedded, so
# this runs with no network and no gpg -- a test needing either is a
# test that silently stops running in a build container.
$(BUILD)/test_pgpverify: test/test_pgpverify.c test/test_pgp_fixture.h test/pgp_node_doc.h daemon/src/pgpverify.c | $(BUILD)
	$(CC) $(CFLAGS) -Idaemon/include test/test_pgpverify.c daemon/src/pgpverify.c -lssl -lcrypto -o $@

$(BUILD)/test_upstreamkeys: test/test_upstreamkeys.c test/test_pgp_fixture.h daemon/src/upstreamkeys.c daemon/src/pgpverify.c daemon/src/persist.c daemon/src/json.c | $(BUILD)
	$(CC) $(CFLAGS) -Idaemon/include test/test_upstreamkeys.c daemon/src/upstreamkeys.c daemon/src/pgpverify.c daemon/src/persist.c daemon/src/json.c -lssl -lcrypto -o $@

$(BUILD)/test_scheduler: test/test_scheduler.c daemon/src/scheduler.c daemon/src/persist.c daemon/src/json.c daemon/src/events.c | $(BUILD) $(BUILD)/generated/events_slots.h $(BUILD)/generated/events_table.h
	$(CC) $(DAEMON_CFLAGS) $^ -o $@

$(BUILD)/test_pipeline: test/test_pipeline.c daemon/src/pipeline.c | $(BUILD)
	$(CC) $(CFLAGS) -Idaemon/include test/test_pipeline.c daemon/src/pipeline.c -o $@

$(BUILD)/test_srcdepth: test/test_srcdepth.c daemon/src/srcdepth.c | $(BUILD)
	$(CC) $(CFLAGS) -Idaemon/include test/test_srcdepth.c daemon/src/srcdepth.c -o $@

$(BUILD)/test_srcupstream: test/test_srcupstream.c daemon/src/srcupstream.c daemon/src/srcfeed.c daemon/src/srcdepth.c daemon/src/kernelpolicy.c daemon/src/persist.c daemon/src/json.c | $(BUILD)
	$(CC) $(DAEMON_CFLAGS) $^ -o $@

$(BUILD)/test_srcpolicy: test/test_srcpolicy.c daemon/src/srcpolicy.c daemon/src/srcdepth.c daemon/src/srcupstream.c daemon/src/srcfeed.c daemon/src/kernelpolicy.c daemon/src/persist.c daemon/src/json.c | $(BUILD)
	$(CC) $(DAEMON_CFLAGS) $^ -o $@

$(BUILD)/test_srcresolve: test/test_srcresolve.c daemon/src/srcresolve.c daemon/src/srcrecord.c daemon/src/pipeline.c daemon/src/srcpolicy.c daemon/src/srcdepth.c daemon/src/srcupstream.c daemon/src/srcfeed.c daemon/src/kernelpolicy.c daemon/src/pkgbad.c daemon/src/persist.c daemon/src/json.c | $(BUILD)
	$(CC) $(DAEMON_CFLAGS) $^ -o $@

$(BUILD)/test_elfcheck: test/test_elfcheck.c daemon/src/elfcheck.c $(BUILD)/cix-init | $(BUILD)
	$(CC) $(CFLAGS) -Idaemon/include test/test_elfcheck.c daemon/src/elfcheck.c -o $@

$(BUILD)/test_clitree: test/test_clitree.c cli/src/cmdtree.h cli/src/genfamilies.h cli/src/usage.h $(BUILD)/generated/cli_ops.h | $(BUILD)
	$(CC) $(CLIENT_CFLAGS) -Icli/src -I$(BUILD) $< -o $@

$(BUILD)/test_web_tree: test/test_web_tree.c | $(BUILD)
	$(CC) $(CFLAGS) test/test_web_tree.c -o $@

# #601: the series palette, computed (OKLab, CVD simulation, contrast).
$(BUILD)/test_web_palette: test/test_web_palette.c | $(BUILD)
	$(CC) $(CFLAGS) test/test_web_palette.c -lm -o $@

$(BUILD)/test_web_vt: test/test_web_vt.c | $(BUILD)
	$(CC) $(CFLAGS) $< -o $@

$(BUILD)/test_docindex: test/test_docindex.c $(BUILD)/generated/api_shapes.h | $(BUILD)
	$(CC) $(CFLAGS) -I$(BUILD) test/test_docindex.c -o $@



$(BUILD)/test_secrets: test/test_secrets.c | $(BUILD)
	$(CC) $(CFLAGS) test/test_secrets.c -o $@

$(BUILD)/test_curl_guards: test/test_curl_guards.c | $(BUILD)
	$(CC) $(CFLAGS) test/test_curl_guards.c -o $@

$(BUILD)/test_curlfetch_resume: test/test_curlfetch_resume.c daemon/src/curlfetch.c | $(BUILD)
	$(CC) $(CFLAGS) -Idaemon/include test/test_curlfetch_resume.c daemon/src/curlfetch.c -lcurl -o $@

$(BUILD)/test_timebounds: test/test_timebounds.c | $(BUILD)
	$(CC) $(CFLAGS) test/test_timebounds.c -o $@

$(BUILD)/test_procfuse: test/test_procfuse.c daemon/src/procfuse.c daemon/src/proctitle.c | $(BUILD)
	$(CC) $(CFLAGS) -Idaemon/include $^ -o $@

# ADR-0248: gcc as a linter, never as a producer. -fsyntax-only, so it
# emits no object and nothing it touches can reach an artifact -- TCC
# still compiles every byte this project ships.
$(BUILD)/test_lint: test/test_lint.c | $(BUILD)
	$(CC) $(CFLAGS) test/test_lint.c -o $@


$(BUILD)/test_http_put: test/test_http_put.c test/test_image_fixture.c test/test_image_fixture_host.c test/test_floor.c client/src/httpclient.c daemon/src/json.c | $(BUILD)
	$(CC) $(CFLAGS) -Iclient/include -Idaemon/include test/test_http_put.c test/test_image_fixture.c test/test_image_fixture_host.c test/test_floor.c client/src/httpclient.c daemon/src/json.c -o $@

$(BUILD)/test_versioning: test/test_versioning.c $(BUILD)/version.h | $(BUILD)
	$(CC) $(CFLAGS) -I$(BUILD) test/test_versioning.c -o $@

$(BUILD)/test_naming: test/test_naming.c | $(BUILD)
	$(CC) $(CFLAGS) test/test_naming.c -o $@

# ADR-0339 point 8: a state change the daemon makes by itself goes
# through the setter that announces it. Reads the source, like
# test_naming, so a new direct assignment fails the release.
$(BUILD)/test_announce: test/test_announce.c | $(BUILD)
	$(CC) $(CFLAGS) test/test_announce.c -o $@

# ADR-0339 point 7: the drift decision, pure, without a daemon -- the
# positive control for a missing announcement.
$(BUILD)/test_events_drift: test/test_events_drift.c daemon/src/events.c daemon/src/json.c | $(BUILD) $(BUILD)/generated/events_slots.h $(BUILD)/generated/events_table.h
	$(CC) $(DAEMON_CFLAGS) test/test_events_drift.c daemon/src/events.c daemon/src/json.c -o $@

$(BUILD)/test_disksnap: test/test_disksnap.c daemon/src/disksnap.c | $(BUILD)
	$(CC) $(DAEMON_CFLAGS) test/test_disksnap.c daemon/src/disksnap.c -o $@

$(BUILD)/test_scrub: test/test_scrub.c daemon/src/scrub.c daemon/src/disk.c daemon/src/diskpart.c daemon/src/diskrole.c daemon/src/partlabel.c daemon/src/persist.c $(CLIENT_SRCS) | $(BUILD)
	$(CC) $(CLIENT_CFLAGS) $^ -o $@

$(BUILD)/test_recipe_docs: test/test_recipe_docs.c | $(BUILD)
	$(CC) $(CFLAGS) test/test_recipe_docs.c -o $@

$(BUILD)/test_listenbind: test/test_listenbind.c | $(BUILD)
	$(CC) $(CFLAGS) test/test_listenbind.c -o $@

$(BUILD)/test_blocking_waits: test/test_blocking_waits.c | $(BUILD)
	$(CC) $(CFLAGS) test/test_blocking_waits.c -o $@

$(BUILD)/test_startup_steps: test/test_startup_steps.c include/startup_steps.h | $(BUILD)
	$(CC) $(CFLAGS) test/test_startup_steps.c -o $@

$(BUILD)/test_hostroll_verdict: test/test_hostroll_verdict.c include/hostroll_verdict.h | $(BUILD)
	$(CC) $(CFLAGS) test/test_hostroll_verdict.c -o $@

$(BUILD)/test_route_verdict: test/test_route_verdict.c include/route_verdict.h | $(BUILD)
	$(CC) $(CFLAGS) test/test_route_verdict.c -o $@

$(BUILD)/test_rootslot_verdict: test/test_rootslot_verdict.c include/rootslot_verdict.h | $(BUILD)
	$(CC) $(CFLAGS) test/test_rootslot_verdict.c -o $@

$(BUILD)/test_rootswitch: test/test_rootswitch.c daemon/src/rootswitch.c daemon/src/esp.c daemon/src/persist.c daemon/src/json.c | $(BUILD)
	$(CC) $(CFLAGS) -Idaemon/include $^ -o $@

$(BUILD)/test_handover_record: test/test_handover_record.c daemon/src/handover.c daemon/src/persist.c daemon/src/json.c | $(BUILD)
	$(CC) $(CFLAGS) -Idaemon/include $^ -o $@

$(BUILD)/test_rootslot: test/test_rootslot.c daemon/src/rootslot.c daemon/src/persist.c daemon/src/json.c | $(BUILD)
	$(CC) $(CFLAGS) -Idaemon/include $^ -o $@

# ADR-0381: the firmware image's stable link and the kernel's firmware path.
$(BUILD)/test_firmware: test/test_firmware.c daemon/src/firmware.c daemon/include/firmware.h | $(BUILD)
	$(CC) $(CFLAGS) -Idaemon/include test/test_firmware.c daemon/src/firmware.c -o $@

# ADR-0381 release 3: the firmware acquisition decision.
$(BUILD)/test_fwacquire_verdict: test/test_fwacquire_verdict.c include/fwacquire_verdict.h | $(BUILD)
	$(CC) $(CFLAGS) test/test_fwacquire_verdict.c -o $@
# ADR-0398: the mode switcher's rule parsing, matching, verdict and plan are
# pure, so they are tested on real rule texts with no device.
$(BUILD)/test_modeswitch: test/test_modeswitch.c daemon/src/modeswitch.c | $(BUILD)
	$(CC) $(CFLAGS) -Idaemon/include $^ -o $@

$(BUILD)/test_dhcpdconf: test/test_dhcpdconf.c include/dhcpdconf.h | $(BUILD)
	$(CC) $(CFLAGS) test/test_dhcpdconf.c -o $@

$(BUILD)/test_dhcprelay: test/test_dhcprelay.c include/dhcprelay.h | $(BUILD)
	$(CC) $(CFLAGS) test/test_dhcprelay.c -o $@

# ADR-0342 (#612): the backward log reader, against what was written.
$(BUILD)/test_logread: test/test_logread.c daemon/src/logread.c daemon/src/logstore.c daemon/src/json.c daemon/src/persist.c daemon/src/apiroute.c | $(BUILD)
	$(CC) $(CFLAGS) -Idaemon/include $^ -o $@

$(BUILD)/test_bootorder: test/test_bootorder.c | $(BUILD)
	$(CC) $(CFLAGS) test/test_bootorder.c -o $@

$(BUILD)/test_daemon_config: test/test_daemon_config.c daemon/src/daemon_config.c daemon/src/persist.c daemon/src/json.c | $(BUILD)
	$(CC) $(CFLAGS) -Idaemon/include $^ -o $@

$(BUILD)/test_releasekey: test/test_releasekey.c daemon/src/releasekey.c daemon/src/base64.c daemon/src/pkicrypto.c | $(BUILD)
	$(CC) $(CFLAGS) -Idaemon/include test/test_releasekey.c daemon/src/releasekey.c daemon/src/base64.c daemon/src/pkicrypto.c -lssl -lcrypto -o $@

$(BUILD)/test_pkicrypto: test/test_pkicrypto.c daemon/src/pkicrypto.c | $(BUILD)
	$(CC) $(CFLAGS) -Idaemon/include test/test_pkicrypto.c daemon/src/pkicrypto.c -lssl -lcrypto -o $@

$(BUILD)/test_trustanchor: test/test_trustanchor.c daemon/src/trustanchor.c daemon/src/pkicrypto.c daemon/src/persist.c daemon/src/json.c | $(BUILD)
	$(CC) $(CFLAGS) -Idaemon/include test/test_trustanchor.c daemon/src/trustanchor.c daemon/src/pkicrypto.c daemon/src/persist.c daemon/src/json.c -lssl -lcrypto -o $@

$(BUILD)/test_forgecommit: test/test_forgecommit.c daemon/src/forgecommit.c daemon/src/base64.c daemon/src/json.c daemon/src/persist.c daemon/src/curlfetch.c | $(BUILD)
	$(CC) $(CFLAGS) -Idaemon/include test/test_forgecommit.c daemon/src/forgecommit.c daemon/src/base64.c daemon/src/json.c daemon/src/persist.c daemon/src/curlfetch.c -lcrypto -lcurl -o $@

$(BUILD)/test_pkgsource: test/test_pkgsource.c daemon/src/pkgsource.c daemon/src/json.c daemon/src/persist.c | $(BUILD)
	$(CC) $(CFLAGS) -Idaemon/include test/test_pkgsource.c daemon/src/pkgsource.c daemon/src/json.c daemon/src/persist.c -o $@
$(BUILD)/test_pkgrepo: test/test_pkgrepo.c daemon/src/pkgrepo.c daemon/src/pkgsource.c daemon/src/json.c daemon/src/persist.c | $(BUILD)
	$(CC) $(CFLAGS) -Idaemon/include test/test_pkgrepo.c daemon/src/pkgrepo.c daemon/src/pkgsource.c daemon/src/json.c daemon/src/persist.c -o $@
$(BUILD)/test_catalogue: test/test_catalogue.c daemon/src/catalogue.c | $(BUILD)
	$(CC) $(CFLAGS) -Idaemon/include test/test_catalogue.c daemon/src/catalogue.c -lcrypto -o $@

$(BUILD)/test_srcfeed: test/test_srcfeed.c daemon/src/srcfeed.c daemon/src/srcdepth.c daemon/src/persist.c daemon/src/json.c | $(BUILD)
	$(CC) $(DAEMON_CFLAGS) $^ -o $@

$(BUILD)/test_srcrecord: test/test_srcrecord.c daemon/src/srcrecord.c daemon/src/persist.c daemon/src/json.c | $(BUILD)
	$(CC) $(DAEMON_CFLAGS) $^ -o $@

$(BUILD)/test_srctrust: test/test_srctrust.c daemon/src/srctrust.c daemon/src/persist.c daemon/src/json.c | $(BUILD)
	$(CC) $(DAEMON_CFLAGS) $^ -o $@

$(BUILD)/test_pkgbad: test/test_pkgbad.c daemon/src/pkgbad.c daemon/src/persist.c daemon/src/json.c | $(BUILD)
	$(CC) $(DAEMON_CFLAGS) $^ -o $@

$(BUILD)/test_api_surfaces: test/test_api_surfaces.c cli/src/genfamilies.h $(BUILD)/generated/cli_ops.h | $(BUILD)
	$(CC) $(CFLAGS) -Icli/src -I$(BUILD) test/test_api_surfaces.c -o $@

$(BUILD)/test_apiroute: test/test_apiroute.c daemon/src/apiroute.c | $(BUILD)
	$(CC) $(CFLAGS) -Idaemon/include test/test_apiroute.c daemon/src/apiroute.c -o $@

$(BUILD)/test_apigen: test/test_apigen.c $(BUILD)/apigen | $(BUILD)
	$(CC) $(CFLAGS) test/test_apigen.c -o $@

$(BUILD)/test_treecopy: test/test_treecopy.c daemon/src/treecopy.c | $(BUILD)
	$(CC) $(CFLAGS) -Idaemon/include test/test_treecopy.c daemon/src/treecopy.c -o $@

$(BUILD)/mkbootroot: image/src/mkbootroot.c daemon/src/persist.c daemon/src/osrelease.c daemon/src/elfcheck.c src/btrfs.c $(BUILD)/version.h | $(BUILD)
	$(CC) $(CFLAGS) -Idaemon/include -Ibuild $(filter %.c,$^) -o $@

$(BUILD)/test_boot: test/test_boot.c test/test_disk_image.c test/test_image_fixture.c test/test_root_tree.c daemon/src/persist.c src/btrfs.c | $(BUILD)
	$(CC) $(CFLAGS) -Itest -Idaemon/include $^ -o $@

$(BUILD)/test_boot_ab: test/test_boot_ab.c test/test_disk_image.c test/test_image_fixture.c test/test_root_tree.c daemon/src/persist.c src/btrfs.c | $(BUILD)
	$(CC) $(CFLAGS) -Itest -Idaemon/include $^ -o $@

$(BUILD)/test_boot_update: test/test_boot_update.c test/test_disk_image.c test/test_image_fixture.c test/test_root_tree.c daemon/src/persist.c src/btrfs.c | $(BUILD)
	$(CC) $(CFLAGS) -Itest -Idaemon/include $^ -o $@

$(BUILD)/test_console_shell: test/test_console_shell.c test/test_disk_image.c test/test_image_fixture.c test/test_root_tree.c daemon/src/persist.c src/btrfs.c | $(BUILD)
	$(CC) $(CFLAGS) -Itest -Idaemon/include $^ -o $@

$(BUILD)/test_console_pki_bootstrap: test/test_console_pki_bootstrap.c test/test_disk_image.c test/test_image_fixture.c test/test_root_tree.c daemon/src/persist.c src/btrfs.c | $(BUILD)
	$(CC) $(CFLAGS) -Itest -Idaemon/include $^ -o $@

# kmod.c: cix-install loads the NIC drivers before listing interfaces
# (#429 follow-on), through the same kmod_load() the daemon uses rather
# than a second way to run modprobe -- which this codebase refused once
# already, when two places knew how to spell modprobe's path.
#
# json.c comes with it: kmod.c also renders module state as JSON for
# the daemon's endpoints (70 jw_*/json_as_string call sites), so the
# object needs the writer even though cix-install never calls that
# half. cix-recover links json.c for its own reasons, so this is the
# established shape rather than a new kind of dependency.
#
# netconf.c: the net.conf format, which cix-install writes at install
# time and cixd both reads at boot and writes on PUT /v1/system/
# management-network. One definition, linked by both, rather than a
# writer in each program.
$(BUILD)/test_nicreport: test/test_nicreport.c image/src/nicreport.c include/nicreport.h include/bootmodules.h | $(BUILD)
	$(CC) $(CFLAGS) test/test_nicreport.c image/src/nicreport.c -o $@

$(BUILD)/test_mkinstalleriso_args: test/test_mkinstalleriso_args.c include/mkinstalleriso_args.h | $(BUILD)
	$(CC) $(CFLAGS) test/test_mkinstalleriso_args.c -o $@

$(BUILD)/test_controlplane_programs: test/test_controlplane_programs.c include/controlplane_programs.h | $(BUILD)
	$(CC) $(CFLAGS) test/test_controlplane_programs.c -o $@

$(BUILD)/cix-install: image/src/cix-install.c image/src/dual_console.c image/src/nicreport.c daemon/src/treecopy.c daemon/src/partlabel.c daemon/src/netconf.c daemon/src/kmod.c daemon/src/elfcheck.c daemon/src/json.c | $(BUILD)
	$(CC) $(CFLAGS) -Idaemon/include $^ -o $@

#
# cix-boot: the UEFI boot manager (ADR-0215), built by TCC like
# everything else (ADR-0362). UEFI uses the Microsoft x64 calling
# convention, and tcc's x86_64-win32 cross target (built by the tcc
# package) has that as its default and its own PE linker -- so this is
# one compile-and-link to PE/COFF, with no ld and no ELF-to-PE step.
#
# -Wl,-subsystem=efiapp is EFI_APPLICATION (10). -image-base keeps any
# section off address zero. -dynamicbase is what makes tccpe emit a
# .reloc directory and clear "relocations stripped", so firmware may
# load the image anywhere; -nxcompat marks it NX-compatible, which newer
# shims check. .sbat stays its own section only because the tcc package
# carries a section class for it (probe-tccefi@2-1 and @5-1).
#
EFI_CC ?= /usr/bin/x86_64-win32-tcc
EFI_CFLAGS := -nostdlib -Wall -Werror -Iinclude
EFI_LDFLAGS := -Wl,-subsystem=efiapp -Wl,-image-base=0x10000 -Wl,-entry=efi_main \
               -Wl,-dynamicbase -Wl,-nxcompat

#
# THE FILE MUST BE EXACTLY ITS SECTIONS, for Secure Boot. Authenticode
# hashes a PE by walking its sections, and bytes after the last one make
# a signer and a verifier disagree. The gcc build's ld appended a COFF
# symbol table there: sbsign warned "data remaining[9216 vs 11422]",
# sbsign and sbverify both accepted it, and shim refused it on a real
# boot with "Verification failed: (0x1A) Security Violation" until
# ld -s stripped it. tccpe writes a symbol table only for debug output
# (-g), which is not passed here, and probe-tccefi@5-1 signed and
# verified this image with no gap reported -- so never add -g.
#
$(BUILD)/cix-xorriso: image/src/cix-xorriso.c | $(BUILD)
	$(CC) $(CFLAGS) $^ -o $@

$(BUILD)/cix-boot.efi: image/src/cix-boot.c include/uefi.h | $(BUILD)
	$(EFI_CC) $(EFI_CFLAGS) -o $@ image/src/cix-boot.c $(EFI_LDFLAGS)

#
# cix-init: pid 1 in every container (ADR-0260). Freestanding -- no
# libc, no headers, its own _start -- and therefore built with neither
# $(CFLAGS)'s include path nor the CRT. -static is load-bearing:
# without it tcc adds a PT_INTERP (probe-tcc-conformance 27). This is
# the one binary in the tree linked -static, named as such in
# CLAUDE.md's toolchain rule; test_cix_init checks the result carries no
# PT_INTERP and no DT_NEEDED so the property cannot rot quietly.
#
$(BUILD)/cix-init: init/src/cix_init.c include/cixinit.h | $(BUILD)
	$(CC) -Wall -Werror -nostdlib -static -Iinclude init/src/cix_init.c -o $@

#
# In SELFTESTS: measured passing inside a composed build container on the
# platform's own tcc by recipes/package/probe-cix-init/1 (2026-09-08),
# which is the list's own rule for membership. It forks cix-init as a
# plain child -- no namespace, mount or capability involved.
#
# In SELFTESTS: measured passing in a composed build container by
# recipes/package/probe-cix-init/5 (2026-09-08). Pure parsing.
$(BUILD)/test_cixinit_table: test/test_cixinit_table.c daemon/src/cixinit_table.c daemon/src/json.c | $(BUILD)
	$(CC) $(CFLAGS) -Idaemon/include $^ -o $@

$(BUILD)/test_cix_init: test/test_cix_init.c include/cixinit.h $(BUILD)/cix-init | $(BUILD)
	$(CC) $(CFLAGS) test/test_cix_init.c -o $@

$(BUILD)/cix-recover: image/src/cix-recover.c image/src/dual_console.c daemon/src/json.c daemon/src/partlabel.c | $(BUILD)
	$(CC) $(CFLAGS) -Idaemon/include $^ -o $@

$(BUILD)/test_dual_console: test/test_dual_console.c image/src/dual_console.c | $(BUILD)
	$(CC) $(CFLAGS) -Iimage/src $^ -o $@

$(BUILD)/console_input_child: test/console_input_child.c | $(BUILD)
	$(CC) $(CFLAGS) $< -o $@

$(BUILD)/console_term_child: test/console_term_child.c | $(BUILD)
	$(CC) $(CFLAGS) $< -o $@

$(BUILD)/dual_console_child: test/dual_console_child.c | $(BUILD)
	$(CC) $(CFLAGS) $< -o $@

$(BUILD)/mkinstalleriso: image/src/mkinstalleriso.c test/test_image_fixture.c daemon/src/persist.c src/btrfs.c include/mkinstalleriso_args.h | $(BUILD)
	$(CC) $(CFLAGS) -Itest -Idaemon/include image/src/mkinstalleriso.c test/test_image_fixture.c daemon/src/persist.c src/btrfs.c -o $@

$(BUILD)/test_installer: test/test_installer.c test/test_disk_image.c test/test_image_fixture.c test/test_image_fixture_host.c test/test_root_tree.c daemon/src/persist.c src/btrfs.c | $(BUILD)
	$(CC) $(CFLAGS) -Itest -Idaemon/include $^ -o $@

clean:
	rm -rf $(BUILD)
