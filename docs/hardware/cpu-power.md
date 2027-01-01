# CPU power controls

> [!CAUTION]
> **Use these controls at your own risk.**
>
> - **Ignoring PROCHOT#** removes the board's own heat protection: the case or the battery can get
>   hotter. Only the CPU still protects itself.
> - **Too low a voltage** can hang the machine or silently corrupt your files. [Check
>   it](#checking-a-setting) before you rely on it, and keep backups.
>
> More in [the risks in detail](#the-risks-in-detail).

A Sony VAIO P slows its CPU down to 800 MHz once a sensor on its board reaches about 53 °C, well
below the CPU's own limit.

Two experimental controls can change that:

| Control | What it does | File |
| --- | --- | --- |
| **PROCHOT#** | Ignore it: the CPU no longer slows down when the board signals that it is too hot. ThrottleStop calls this BD PROCHOT. | `external_prochot` |
| **Voltage** | Lower it: the CPU runs each frequency at a lower voltage than the BIOS sets. | `voltage_max_mV`, `pstate_mV` |

They are for the Atom Z5xx and Z6xx and are **off by default**; the driver does not need them. On
the one Z6xx board tested, the [Fujitsu
Q550](../devices/tablets/fujitsu-stylistic-q550.md#sleep-and-power), the BIOS already ignores
PROCHOT#, so there is no switch for it; the voltage files are there, but no lower voltage has been
tried. For measured results, see [Sony VAIO P (Gen
2)](../devices/umpc/sony-vaio-p-gen-2.md#observed-prochot-and-voltage-steps-vpcp115jc).

## Switching the controls on

Write the module option:

```sh
echo 'options poulsback cpu_power_control=1' | sudo tee /etc/modprobe.d/poulsback-cpu-power-control.conf
```

<a id="rebuild-the-initramfs"></a>
Then rebuild the initramfs. On Debian:

```sh
sudo update-initramfs -u -k all
```

On Alpine, whose initramfs keeps its own copy of `/etc/modprobe.d`:

```sh
k=$(cat /usr/share/kernel/poulsback/kernel.release) && sudo mkinitfs -o "/boot/initramfs-$k" "$k"
```

On systems with dracut, while the Poulsback kernel runs (this rebuilds the running kernel's image):

```sh
sudo dracut -f
```

Reboot. This then lists the controls:

```sh
ls /sys/devices/system/cpu/poulsback_cpu_power_control/
```

If the directory is missing, see [where the controls appear](#where-the-controls-appear).

To try the controls for one boot only, add `poulsback.cpu_power_control=1` to the kernel command
line in the boot menu instead.

Switching them on changes no setting yet: every value still starts as the BIOS set it.

## Using the controls

Ignore the board's PROCHOT# (where the file exists):

```sh
echo 0 | sudo tee /sys/devices/system/cpu/poulsback_cpu_power_control/external_prochot
```

Set a voltage ceiling, here 950 mV:

```sh
echo 950 | sudo tee /sys/devices/system/cpu/poulsback_cpu_power_control/voltage_max_mV
```

Or set the voltage of one frequency (kHz, then mV):

```sh
echo '1600000 937.5' | sudo tee /sys/devices/system/cpu/poulsback_cpu_power_control/pstate_mV
```

See the frequencies with their BIOS and current voltages:

```sh
cat /sys/devices/system/cpu/poulsback_cpu_power_control/pstates
```

A value stays until you change it, unload the module or reboot.

| File | Read | Write |
| --- | --- | --- |
| `external_prochot` | `1` if the CPU obeys the board's PROCHOT# signal on every CPU, `0` if on none, `mixed` otherwise | `0` to ignore the signal, `1` to obey it again |
| `pstates` | one line per P-state, fastest first: frequency in kHz, the BIOS voltage in mV, the voltage in the frequency driver's table in mV (the highest one where CPUs differ) | — |
| `voltage_max_mV` | the voltage ceiling in mV, `0` for none | a ceiling such as `950` or `937.5`; `0` removes it |
| `pstate_mV` | — | `KHZ MV` sets one P-state; `KHZ 0` clears that request; `reset` clears every request and the ceiling |

A write that fails changes nothing:

| Error | When |
| --- | --- |
| `EINVAL` | a value that does not parse; a frequency that is not in `pstates`; a voltage above the BIOS voltage of its P-state; a result below the CPU's lowest factory voltage |
| `ENODEV` | a ceiling or a `reset` where the voltage controls do not work (see [where the controls appear](#where-the-controls-appear)) |

## Checking a setting

Before you keep a voltage, run a verifying load at the top frequency for longer than your usual
work:

```sh
stress-ng --cpu 0 --cpu-method all --verify --timeout 30m --metrics-brief
```

Watch the kernel log for machine checks:

```sh
sudo dmesg | grep -i -E 'mce|machine check|hardware error'
```

A failed verification, a machine check, a hang or a reboot means the voltage is too low for this
chip.

Before and after testing a voltage, check the installed packages so damage shows up and can be dated
(for example, on Debian, with one of these commands):

```sh
debsums -c
```

```sh
sudo dpkg --verify
```

After a hang or a power loss, also check the file system before relying on the system again.

## Settings at boot

The controls start with the BIOS values at every boot. To set them at every boot:

1. Switch the controls on [at every boot](#switching-the-controls-on).
2. Create the settings directory:

    ```sh
    sudo mkdir -p /etc/poulsback
    ```

    Write your settings, one control and its value per line:

    ```sh
    printf 'external_prochot 0\nvoltage_max_mV 950\n' | sudo tee /etc/poulsback/cpu-power-control.conf
    ```

3. Run the settings at boot, with [systemd](#with-systemd), [OpenRC](#with-openrc) or
   [runit](#with-runit).

Lines take the form `NAME VALUE`, where `NAME` is `external_prochot`, `voltage_max_mV` or
`pstate_mV`; for example `pstate_mV 1333000 925`. The lines are written in order. Empty lines and
lines starting with `#` are skipped. A line that names anything else, or that the control refuses,
is reported in the system log, and the other lines still apply.

Packages switch nothing on and write no configuration: run the settings at boot with the init system
you have.

### With systemd

Debian, and Gentoo with systemd. Enable the service:

```sh
sudo systemctl enable --now poulsback-cpu-power-control
```

### With OpenRC

Alpine and Gentoo. Write the script that applies the settings at boot:

```sh
printf '#!/bin/sh\n/usr/libexec/poulsback/cpu-power-control boot &\n' | sudo tee /etc/local.d/poulsback-cpu-power-control.start
```

Write the one that ends the boot cleanly at shutdown:

```sh
printf '#!/bin/sh\n/usr/libexec/poulsback/cpu-power-control shutdown\n' | sudo tee /etc/local.d/poulsback-cpu-power-control.stop
```

Make both executable:

```sh
sudo chmod +x /etc/local.d/poulsback-cpu-power-control.start /etc/local.d/poulsback-cpu-power-control.stop
```

Enable OpenRC's `local` service, which runs them:

```sh
sudo rc-update add local default
```

The settings apply from the next boot.

### With runit

Void. Add the settings to the script that runs at boot:

```sh
echo '/usr/libexec/poulsback/cpu-power-control boot &' | sudo tee -a /etc/rc.local
```

Add the clean end to the one that runs at shutdown:

```sh
echo '/usr/libexec/poulsback/cpu-power-control shutdown' | sudo tee -a /etc/rc.shutdown
```

The settings apply from the next boot.

With any other init system, run the same two commands: `cpu-power-control boot &` at boot and
`cpu-power-control shutdown` at shutdown. Both are needed: without the second, every next boot looks
like one after a hang and keeps the BIOS values.

### After a hang or a power loss

The next boot keeps the BIOS values, so a hang does not repeat at every boot. The settings apply
again after the next clean shutdown or reboot.

This command applies them at once:

```sh
sudo /usr/libexec/poulsback/cpu-power-control apply
```

[The boot guard](#the-boot-guard) explains the details and where it cannot
work, such as a live system.

## Switching the controls off

Put back the BIOS voltages now:

```sh
echo reset | sudo tee /sys/devices/system/cpu/poulsback_cpu_power_control/pstate_mV
```

Obey PROCHOT# again now:

```sh
echo 1 | sudo tee /sys/devices/system/cpu/poulsback_cpu_power_control/external_prochot
```

Stop applying settings at boot, with any init system:

```sh
sudo rm /etc/poulsback/cpu-power-control.conf
```

To keep the controls out:

- **For one boot:** remove `poulsback.cpu_power_control=1` from the kernel command line in the boot
  menu.
- **At every boot:** remove `/etc/modprobe.d/poulsback-cpu-power-control.conf` and
  [rebuild the initramfs](#rebuild-the-initramfs).

## The risks in detail

**Ignoring the board's overheat signal, PROCHOT#, removes the board's own heat protection.** The
board's embedded controller asserts PROCHOT# from its own temperature readings, which can cover
the case, the battery and other chips, not only the CPU.

Ignored, nothing slows the CPU down for them any more, and parts the maker meant to keep cooler,
such as the case surface or the battery, can get hotter. Only the CPU's own thermal monitor
still protects the CPU itself, at its own limit.

**Too low a voltage can hang the machine or silently corrupt data.** A wrong result in a
calculation can end up in a file you save, in a package being installed or in the file system,
with no error at the time.

A setting that passes a short test can still fail rarely, under another load or at another
temperature. Every chip is different: a voltage that is stable on one machine may not be on
another of the same model.

Apply settings at boot only through the [boot guard](#settings-at-boot), so a hang does not repeat
at every boot.

## How it works

The module reads no temperature and changes nothing on its own: there is no thermal control loop,
and a value changes only when root writes it.

Unmarked statements describe this repository's code. The others say what they rest on:

| Basis | What it means |
| --- | --- |
| Datasheet | A public Intel document, by section. SDM is the Intel Software Developer's Manual, volume 4. |
| Observed | Our runs on the boards listed in [Devices](../devices/index.md) |
| Inference | A conclusion of ours, not measured |

### Where the controls appear

The directory `/sys/devices/system/cpu/poulsback_cpu_power_control/` appears when all of these hold:

| Condition | Needed |
| --- | --- |
| Board | One where the `poulsback` module loads |
| CPU | Intel family 6, model `1CH` (Atom Z5xx) or `26H` (Atom Z6xx and E6xx) |
| Module parameter | `cpu_power_control` [switched on](#switching-the-controls-on); it is off by default |

The files in it differ:

| File | Present | Works |
| --- | --- | --- |
| `external_prochot` | Only if the BIOS left the external PROCHOT# signal enabled on every CPU ([HW-CPU-001](../re/register.md#hw-cpu-001)) | Wherever it is present. Where the BIOS disabled the signal, it is already ignored and there is nothing to switch. |
| The voltage files | On every supported CPU | Only where the `acpi-cpufreq` frequency driver runs and the BIOS P-state table passes the checks under [limits](#limits) |

Where the voltage files do not work, `pstates` is empty and every voltage write fails:
`voltage_max_mV` and `reset` with `ENODEV`, a `KHZ MV` request with `EINVAL`.

The module parameter is read-only while the module runs, so a change takes a reboot. This shows it:

```sh
cat /sys/module/poulsback/parameters/cpu_power_control   # Y when on
```

**Your board.** Whether it has `external_prochot`, its BIOS P-state table, its lowest factory
voltage and what was verified are under **Sleep and power** on its page
([HW-CPU-003](../re/register.md#hw-cpu-003)):

- [Dell Inspiron 1210](../devices/netbooks/dell-inspiron-1210.md#sleep-and-power)
- [Fujitsu LOOX U/C50N](../devices/umpc/fujitsu-loox-u-c50n.md#sleep-and-power)
- [Fujitsu STYLISTIC Q550](../devices/tablets/fujitsu-stylistic-q550.md#sleep-and-power)
- [Sony VAIO P (Gen 2)](../devices/umpc/sony-vaio-p-gen-2.md#sleep-and-power)

### How voltage requests combine

Each P-state runs at the lowest of:

- its BIOS voltage;
- the ceiling (`voltage_max_mV`);
- its own request (`pstate_mV`);
- the voltage of the next faster P-state.

The last rule keeps a slower P-state from ever running above a faster one. Two examples:

| Request | Effect |
| --- | --- |
| A ceiling of 950 mV | Lowers only the P-states the BIOS set above 950 mV |
| A lower voltage for the top P-state alone | Also pulls down every slower P-state still above it |

The bounds of a request:

| Bound | Rule |
| --- | --- |
| Highest | The BIOS voltage: no control raises a voltage above it |
| Lowest | The CPU's lowest factory voltage, which is the voltage of the slowest P-state; a request below it fails with `EINVAL` |
| Step | 12.5 mV; a value between two steps takes the lower one |

`pstates` reads the voltages from the frequency driver's own tables, the values every P-state change
writes.

A write gives each CPU the new voltage of its current P-state at once, and once more after a short
pause, for a P-state change that was under way at the same moment. A change held up for longer than
that pause can still write the old voltage, which then holds until that CPU's next P-state change.

### The boot guard

`/usr/libexec/poulsback/cpu-power-control` works as a boot guard. It keeps a mark on disk while the
settings are in use, in `/var/lib/poulsback/cpu-power-control-running`:

| When | What it does |
| --- | --- |
| Boot | Writes the mark and flushes it to disk, then applies the settings. It waits up to 60 s for the module's directory and, when the settings contain a voltage, for `pstates` to fill; the rest of the boot does not wait for it. Where `pstates` stays empty, it says so and writes the settings all the same: the voltages are refused, `external_prochot` applies. |
| Boot with `cpu_power_control` off | Does not wait: logs `off (the default): set poulsback.cpu_power_control=1` and applies nothing |
| Clean shutdown or reboot, or stopping the service | First puts back the BIOS values, then removes the mark |
| Boot that finds the mark still there | The previous run ended in a hang, a power loss or a kernel panic: keeps the BIOS values and says so in the system log |

This shows its messages:

```sh
journalctl -t poulsback
```

Without systemd, look in the system log, such as `/var/log/messages`.

What the guard cannot do:

- **Tell why a boot ended badly.** It cannot tell a hang the settings caused from any other, so every
  unclean end skips one boot's settings.
- **Work without a lasting `/var`.** The mark must survive a reboot: where `/var` does not (a live
  system, `/var` on tmpfs), the guard cannot see an unclean end.

A module option in `/etc/modprobe.d` cannot set voltages: settings at boot go only through this
guard.

### PROCHOT# and the thermal monitor

PROCHOT# is one bi-directional pin per package (datasheet: Z5xx 319535 sections 5.1.2 and 5.1.5; Z6xx
325310 sections 5.2 and 5.2.4):

| Direction | What happens |
| --- | --- |
| Output | The CPU asserts it when its own thermal sensor finds the die at its maximum operating temperature |
| Input | A board asserting it activates the CPU's thermal control circuit, if the Intel Thermal Monitor (TM1 or TM2) is enabled, until the board releases it |

The BIOS must enable the Thermal Monitor's automatic mode for the CPU to run within specification
(datasheet, the same sections).

The switches are bits of `IA32_MISC_ENABLE` (MSR `1A0H`):

| Bit | What it does | Basis | The controls |
| --- | --- | --- | --- |
| 3 | Enables the automatic thermal control circuit | Datasheet: SDM section 2.3, table 2-4 | Leave it as the BIOS set it |
| 13 | Enables TM2 | Datasheet: SDM section 2.3, table 2-4 | Leave it as the BIOS set it |
| 17 | Decides whether the CPU obeys external PROCHOT# | Observed: [HW-CPU-001](../re/register.md#hw-cpu-001); the SDM table does not list it | `external_prochot` shows and writes it on every CPU |

So with PROCHOT# ignored, the CPU still drives the pin as an output when it is hot itself, and its
own thermal monitor stays as the BIOS set it. The module's code calls the switch
`CPU_POWER_BD_PROCHOT`.

**Other CPUs (datasheet).** Some later Intel CPUs have the PROCHOT# input switch in bit 0 of
`MSR_POWER_CTL` (MSR `1FCH`; `ENABLE_BIDIR_PROCHOT`, SDM section 2.17.9, table 2-53). SDM table 2-4
lists no such register for these CPUs, and neither the datasheets nor that table name a second
PROCHOT# input switch for them.

### P-states and voltages

Software selects and reads P-states through two registers:

| Register | Bits | What it holds | Basis |
| --- | --- | --- | --- |
| `IA32_PERF_CTL` (MSR `199H`) | 16-bit value | The P-state to run; separate for each logical CPU | Datasheet: SDM table 2-4 |
| `IA32_PERF_STATUS` (MSR `198H`) | 15:0 | The current P-state | Datasheet: SDM table 2-4 |
| `IA32_PERF_STATUS` | 44:40 | The highest bus ratio | Datasheet: SDM table 2-4 |
| `IA32_PERF_STATUS` | 47:32 | The CPU's highest factory P-state value | Observed, all four boards: [HW-CPU-003](../re/register.md#hw-cpu-003) |
| `IA32_PERF_STATUS` | 63:48 | The CPU's lowest factory P-state value | Observed, all four boards: [HW-CPU-003](../re/register.md#hw-cpu-003) |

On each board the two factory values equal the first and last entries of its BIOS table, and their
ratio matches bits 44:40.

A P-state value has two parts (observed, all four boards:
[HW-CPU-002](../re/register.md#hw-cpu-002)):

| Bits | What they hold |
| --- | --- |
| 12:8 | The bus ratio |
| 5:0 | The voltage code (VID): the voltage is 712.5 mV + 12.5 mV × VID |

This agrees with the VID tables in the Z5xx (319535) and Z6xx (325310) datasheets, whose pin codes
count the other way, and with the voltages the BIOS P-state tables give.

**How a new voltage reaches the CPU:**

1. The kernel's `acpi-cpufreq` driver reads the BIOS P-state table (ACPI `_PSS`).
2. The controls change the voltage bits of its entries in `acpi-cpufreq`'s own table, and give each
   CPU the new value of its current state.
3. `acpi-cpufreq` writes an entry's value to `IA32_PERF_CTL` at every frequency change, after resume
   too. It recognises the current state by comparing `IA32_PERF_STATUS` with the same entries.

The frequency driver, its governors and its statistics see the same table and keep working as
before. A table read for a new policy gets the requested values back before its first use; one read
again as a CPU comes back gets them right after the CPU is up.

**Measured so far (observed).** One Atom Z530 ran a verifying load at lowered voltages
([HW-CPU-004](../re/register.md#hw-cpu-004)). Video decode speed with these controls is not yet
measured.

### Suspend, resume and CPU hotplug

Suspend to RAM keeps the settings. The first CPU stays online; every other CPU goes offline and
comes back, as a CPU taken offline by hand does:

| Event | PROCHOT# switch | Voltages |
| --- | --- | --- |
| Resume, first CPU | The kernel restores `IA32_MISC_ENABLE`, which holds it | The frequency driver writes the CPU's P-state again from its table, which keeps the requested voltages |
| Another CPU goes offline | The CPU gets the BIOS switch back | — |
| Another CPU comes back | The controls set it again at once | The frequency driver reads the BIOS table anew, and the controls put the requested voltages into it right after the CPU is up |
| The module is unloaded | The BIOS value is put back; a CPU that is offline at the time got it back as it went down | The BIOS values are put back; a CPU that is offline at the time reads the BIOS table again when it returns |

The other CPUs take the same path at a resume from hibernation.

What our runs showed (observed):

| Board | Test | Result |
| --- | --- | --- |
| Sony VAIO P, Fujitsu LOOX | CPU1 taken offline and back | It came back with the switch set to ignore PROCHOT# and the lowered voltage of its current P-state |
| Sony VAIO P, Fujitsu LOOX | Suspend to RAM with PROCHOT# ignored and a voltage ceiling (950 mV on the VAIO P, 1050 mV on the LOOX) | Both CPUs still ignored PROCHOT# and ran their current P-state at the lowered voltage; `reset` and `external_prochot 1` then brought back the BIOS values |
| Fujitsu Q550/C | Suspend to RAM, no voltage lowered | The P-state table and both CPUs' P-state values were the same as before |

### Why the graphics module carries them

The controls are part of the `poulsback` module, not a module of their own:

- **One module.** The project keeps one kernel module, which its build signs and every package already
  ships and loads early. A second module would need its own build entry, packages and loading on each
  distribution for a few hundred lines.
- **The right machines.** The `poulsback` module loads only on a machine whose GPU it knows, so the
  controls exist only there, and only on the [CPUs above](#where-the-controls-appear): Cedar Trail's
  is not one of them. Any other machine gets nothing: no directory, and the
  [boot service](#settings-at-boot) applies nothing.

## Limits

### What the voltage controls need

- The `acpi-cpufreq` frequency driver.
- A BIOS that selects P-states through the MSRs (an ACPI `_PCT` in the fixed hardware space), as on
  all four boards above.
- A BIOS P-state table that passes these checks:

| What is checked | Rule |
| --- | --- |
| Each entry | Its status value equals its control value, and holds nothing but a ratio and a VID |
| Frequencies | They fall with the ratio, and each is within 1 % of its ratio times one bus clock (133 or 100 MHz) |
| Voltages | The VID never rises as the frequency falls |
| Ends of the table | The first and last entries equal the CPU's highest and lowest factory values |

With any other table, the voltages stay as the BIOS set them and the kernel log says so once.

### The lowest voltage is not a safe one

This section is inference.

The lower bound is the CPU's own lowest factory voltage, the one its slowest P-state uses. It only
keeps every voltage inside the range the CPU itself uses: it is not a safe minimum for any faster
P-state, which the CPU is specified to run at a higher voltage.

On the VAIO P, for example, the controls accept 850 mV at 1600 MHz, 250 mV below the BIOS value.
Whether a chip runs there is what a stability test finds out, and a value too low can hang the
machine or corrupt data silently.

The datasheet minimums are lower still: 0.80 V for the Z5xx and 0.70 V for the Z6xx core at its
lowest frequency (319535, 325310).

### Atom E6xx (Tunnel Creek)

This section is inference: the voltage controls have not been tested on an E6xx. These CPUs share the
model number `26H`, and we have no E6xx datasheet. The same table checks apply, so the voltage
controls work only where the BIOS table and factory values agree as above.
