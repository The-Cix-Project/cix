# Guides

Task-oriented "how do I do X" instructions for building, installing, operating, and extending Cix. Each guide has exactly one job and links to the ADR/API doc that owns the "why"/"contract" behind it rather than restating it — see [`docs/README.md`](../README.md) for how this category relates to the rest of the documentation set.

**Getting started** — first contact with a new box:

| Guide | Job |
|---|---|
| [`quickstart.md`](quickstart.md) | The fastest real path to a first running container |
| [`installing.md`](installing.md) | Building and using the installer ISO: Secure Boot, partitioning, first boot |
| [`building-cix.md`](building-cix.md) | What a Cix build needs, how a release is cut and reaches a host as a publish, and building an installer ISO on a running box |
| [`maintaining-cix.md`](maintaining-cix.md) | What maintainers need to know about changing, testing and releasing Cix |

**Operating** — running and administering an installed box day to day:

| Guide | Job |
|---|---|
| [`cli-reference.md`](cli-reference.md) | The full `cixctl` command surface |
| [`web-dashboard.md`](web-dashboard.md) | A tour of the browser dashboard |
| [`web-ux-guidelines.md`](web-ux-guidelines.md) | The dashboard's design system — the one widget per job, and the logic that keeps it consistent (for anyone changing the web) |
| [`containers-and-services.md`](containers-and-services.md) | Running containers and declaring them as deployments |
| [`images.md`](images.md) | Images: manifests, image recipes, versions, and reclaiming old versions |
| [`network-services.md`](network-services.md) | DNS, DHCP, NTP and syslog: standing them up, registering servers, health and drain |
| [`staying-updated.md`](staying-updated.md) | Keeping an already-installed system current: the host roll for the control plane and kernel, and packages |
| [`rolling.md`](rolling.md) | What rolls and how far: source policy (channel, depth `n`/`n-1`), the recipe and `cbs revise`, and what an image takes (`rolling` entries, artifact policy) |
| [`administration.md`](administration.md) | Monitoring, backup/restore, and disk management day to day |
| [`storage.md`](storage.md) | Disks, the five assignable roles and what each is for, btrfs vs ext4, snapshots and quotas |
| [`reinstall-and-restore.md`](reinstall-and-restore.md) | Wiping and reinstalling a host, and what a reinstall destroys that a backup cannot carry |
| [`networking.md`](networking.md) | Networks, physical/VLAN interface attachment, and routing |
| [`security.md`](security.md) | PKI, HTTPS, and LDAP-backed Unix/SSH accounts |
| [`mcp.md`](mcp.md) | Letting an agent use Cix through MCP: the switch, its own principal in `cix-agents`, and pointing Claude Code at the gateway |

**Extending** — building on top of Cix:

| Guide | Job |
|---|---|
| [`writing-recipes.md`](writing-recipes.md) | The complete `pkg` recipe format, with a real worked example |
| [`remote-development.md`](remote-development.md) | Getting a change onto a real box with no SSH, through a compile probe and a release, and proving it landed |
| [`kernel-build-and-ab-updates.md`](kernel-build-and-ab-updates.md) | How a kernel reaches a host through the host roll and the A/B slots, and how to roll one back |

Unlike `docs/adr/`, these are living documents with no numeric prefix — edited in place as the mechanism each one documents changes, not an append-only historical sequence. See `docs/README.md`'s own "Taxonomy and naming" section for the full rule.
