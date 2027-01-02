# Devices

Each page in this section describes one hardware model or chassis generation: its hardware identity,
boot configuration, subsystem support status, known quirks and latest measured numbers. Chipset-wide
contracts for Poulsbo (GMA 500), Oak Trail and Tunnel Creek (GMA 600) live in
[Platforms](../hardware/platforms.md), those of Cedar Trail (GMA 3600) in
[Cedar Trail](../using/limits.md#cedar-trail).

## Device catalog

Each tested machine has its own row below; variants that share a chassis generation link to the
same model page. The one Tunnel Creek board that ran the driver has no page yet; its results are in
[Tunnel Creek](../hardware/platforms.md#tunnel-creek).

| Device | Form factor | Also sold as | Platform | CPU | GPU | Tested by | Page |
| --- | --- | --- | --- | --- | --- | --- | --- |
| Dell Inspiron 1210 | Netbook | Dell Inspiron Mini 12 | Poulsbo | Atom Z520 | GMA 500 (`8086:8108`) | [ishad0w](https://github.com/ishad0w) | [Dell Inspiron 1210](netbooks/dell-inspiron-1210.md) |
| Fujitsu STYLISTIC Q550/C | Tablet | Fujitsu STYLISTIC Q550 | Oak Trail | Atom Z670 | GMA 600 (`8086:4102`) | [ishad0w](https://github.com/ishad0w) | [Fujitsu STYLISTIC Q550](tablets/fujitsu-stylistic-q550.md) |
| Fujitsu STYLISTIC Q552 | Tablet | — | Cedar Trail | Atom N2600 | GMA 3600 (`8086:0be1`) | [poulsback-remote-lab](#remote-lab) | [Fujitsu STYLISTIC Q552](tablets/fujitsu-stylistic-q552.md) |
| Fujitsu LOOX U/C50N | UMPC | Fujitsu LifeBook U2010, Fujitsu LifeBook U820 | Poulsbo | Atom Z550 | GMA 500 (`8086:8108`) | [ishad0w](https://github.com/ishad0w) | [Fujitsu LOOX U/C50N](umpc/fujitsu-loox-u-c50n.md) |
| Sony VAIO P VGN-P698E | UMPC | Sony VAIO P (Gen 1) | Poulsbo | Atom Z530 | GMA 500 (`8086:8108`) | [lbotinelly](https://github.com/lbotinelly) | [Sony VAIO P (Gen 1)](umpc/sony-vaio-p-gen-1.md) |
| Sony VAIO P VPCP115JC | UMPC | Sony VAIO P (Gen 2) | Poulsbo | Atom Z530 | GMA 500 (`8086:8108`) | [ishad0w](https://github.com/ishad0w) | [Sony VAIO P (Gen 2)](umpc/sony-vaio-p-gen-2.md) |
| Sony VAIO P VPCP118KX | UMPC | Sony VAIO P (Gen 2) | Poulsbo | Atom Z550 | GMA 500 (`8086:8108`) | [DoubleDensity](https://github.com/DoubleDensity) | [Sony VAIO P (Gen 2)](umpc/sony-vaio-p-gen-2.md) |

## Remote lab

In the `Tested by` column, `poulsback-remote-lab` stands for hardware that was made available to the
project for tests. The other names in the table are people who test on machines of their own; here the
project runs the tests itself, over SSH.

The first machines are two [Fujitsu STYLISTIC Q552](tablets/fujitsu-stylistic-q552.md) tablets, one with
Debian 12 i386 and one with Debian 12 amd64. Every result for the GMA 3600 in this documentation comes
from them. Machines from the community can join later.

## Naming and URL stability

- **Slug format:** `<vendor>-<home-market-model>` in lowercase `kebab-case`, with a hyphenated
  generation suffix (`-gen-1`, `-gen-2`) when one chassis generation spans many SKUs. For example,
  [Sony VAIO P (Gen 1)](umpc/sony-vaio-p-gen-1.md) covers the `VGN-P` generation, while
  [Sony VAIO P (Gen 2)](umpc/sony-vaio-p-gen-2.md) covers `VPCP11x`.
- **Directory:** pages are grouped by form factor: `netbooks/`, `tablets/` and `umpc/`. A new form
  factor gets its directory with its first device.
- **Home-market model first:** the file name uses the manufacturer's domestic model name (for
  example `fujitsu-loox-u-c50n.md` for Fujitsu's Japanese UMPC). Regional rebrands such as
  LifeBook U2010, LifeBook U820 or Inspiron Mini 12 are listed in the page introduction, the
  `Also sold as` row of `Identity` and this catalog so site search and `grep` find every variant.
- **Immutable URLs:** once published, a page's directory and slug are never renamed or reused, so
  deep-links from the documentation and external references remain valid. Every device page keeps
  the same ten canonical `##` section headings so section anchors (`#identity`, `#observed-variants`,
  `#boot-and-setup`, `#support-status`, `#display`, `#graphics`, `#video`, `#sleep-and-power`,
  `#quirks`, `#verification`) work across every device.

## Metrics and contributions

- [Device metrics](../development/device-metrics.md) defines every canonical `Metric ID`, its unit,
  its measurement procedure and the baseline conditions that keep numbers comparable across devices.
- [Adding a device](../development/adding-a-device.md) explains how to add a new device page or
  update an existing one.
  Partial reports are welcome when a machine lacks an external monitor or a subsystem has not been
  exercised yet.
