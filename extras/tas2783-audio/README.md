# Speaker profile for TI TAS2783 amplifiers

**Not part of AtropOS.** No package or image installs this folder. Add it by
hand, and only if your laptop needs it.

## What it is for

Some newer laptops drive their speakers with Texas Instruments TAS2783
amplifiers on SoundWire. ALSA needs a profile, `tas2783.conf`, to use them.
`alsa-ucm-conf` 1.2.16.1 does not have it yet. Without it the whole sound card
fails to load: no speakers, headphones or microphones, only "Dummy Output".

`tas2783.conf` is an unmodified copy from
[alsa-ucm-conf](https://github.com/alsa-project/alsa-ucm-conf), commit
`81ab445122`. Its license (BSD-3-Clause) is in `LICENSE`.

Tested on an HP OmniBook X Flip 14-kc0xxx (board 8EA1) with kernel 7.3.9. On
kernel 6.18 that laptop's speakers are not detected, and this does not help.

## Do you need it?

    amixer -c amdsoundwire info | grep Components
    ls /usr/share/alsa/ucm2/sof-soundwire/tas2783.conf

You need it if `Components` contains `spk:tas2783` and the file does not
exist. If the file exists, `alsa-ucm-conf` already has it: stop here.

## Add it

From this folder:

    sudo transactional-update -c run sh -c 'f=/usr/share/alsa/ucm2/sof-soundwire/tas2783.conf; test ! -e "$f" && printf "%s\n" "$1" > "$f" && chmod 644 "$f"' sh "$(cat tas2783.conf)"

Restart. `wpctl status` should now list a speaker, headphones and microphones.

## Still no sound from the speakers?

The amplifiers also need their firmware. Check:

    sudo dmesg | grep -i tas2783

If it says `Failed to read fallback fw binary` or `error playback without fw
download`, the driver may be asking for a name that linux-firmware does not
use. On board 8EA1 it asks for `8EA1-0-0x9.bin`, but the file is called
`8EA1-0-0-0x9.bin`. This is a
[known upstream bug](https://ratatoskr.run/linux-sound/2026/08/17413658).

For **board 8EA1 only** (`cat /sys/class/dmi/id/board_name`), link the names:

    sudo transactional-update -c run sh -c 'cd /usr/lib/firmware && for u in 9 C; do ln -s ti/audio/tas2783/8EA1-0-0-0x$u.bin.xz 8EA1-0-0x$u.bin.xz; done'

Then restart, and start at a low volume. The firmware holds the speaker tuning,
and there are two versions for this board: `8EA1-0-0-*` ("AAC") and `8EA1-1-0-*`
("FG"), probably for different speaker makers. We know no way to tell which one
a laptop needs. If the sound is distorted or oddly quiet, stop and link the
other version. Do not use another board's files.

`port 2 not supported for TX` in the log is about recording from the
amplifiers. Playback works despite it.

## Remove it

When `alsa-ucm-conf` ships its own `tas2783.conf`, the update should replace
this copy and there is nothing to do. To remove it before then:

    sudo transactional-update -c run rm /usr/share/alsa/ucm2/sof-soundwire/tas2783.conf

If you linked the firmware, remove the links too:

    sudo transactional-update -c run rm /usr/lib/firmware/8EA1-0-0x9.bin.xz /usr/lib/firmware/8EA1-0-0xC.bin.xz

Restart afterwards. You can also pick the previous version at startup.
