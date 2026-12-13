MIDI-CI Patch Display (LCD-PAR-S035)
####################################

Overview
********

This Zephyr RTOS application displays the active patch name of a connected
MIDI-CI synthesizer on an NXP ``LCD-PAR-S035`` touchscreen using LVGL, with
touch controls over 5-pin DIN MIDI 1.0:

* **Patch screen**: Displays the active patch name, synthesizer model, MIDI
  channel, and program number, with ``< PREV`` and ``NEXT >`` buttons to step
  through patches.
* **List screen** (``LIST``): Browses the synthesizer's program list across
  pages with direct tap-to-select.
* **Knobs screen** (``KNOBS``): Bi-directional parameter sliders populated
  from the synthesizer's MIDI-CI parameter list, synchronised live with
  physical knob turns and paged automatically when a synthesizer exposes more
  than four parameters.
* **SYNC**: Re-runs MIDI-CI discovery and subscriptions (for example after
  switching to a different synthesizer).
* **Dark / Light mode**: Starts in dark mode by default for stage visibility
  (``CONFIG_LV_THEME_DEFAULT_DARK``) with a top-right toggle button to switch
  between dark and light schemes at runtime.

The interactive ``midi_ci`` Zephyr Shell remains available on the MCU-Link
serial console alongside the touchscreen interface.

Status and Limitations
**********************

This project is a work in progress. Currently, only a single MIDI-CI
synthesizer per MIDI IN / OUT pair is supported.

Modules and Libraries Used
**************************

* **zephyr-midi** (``https://github.com/jw-smaal/zephyr-midi``):
  Serial MIDI 1.0 UART driver and UMP SysEx7 translation.
* **midi2** by **Saulo Verissimo**
  (``https://github.com/sauloverissimo/midi2``):
  MIDI 2.0 and MIDI-CI protocol handling.
* **LVGL** (bundled via Zephyr):
  Touchscreen UI and capacitive touch input.

Verified Synthesizers
*********************

Tested over 5-pin DIN MIDI 1.0 on the NXP FRDM-MCXN947 against:

* **KORG modwave** (firmware 2.1.8)
* **KORG multi/poly** (firmware 1.1.2)
* **KORG opsix** (firmware 3.1.2)

Hardware Setup
**************

* **Board**: NXP FRDM-MCXN947 (``frdm_mcxn947/mcxn947/cpu0``)
* **Display Shield**: NXP ``LCD-PAR-S035`` in 8080 parallel FlexIO mode
  (``lcd_par_s035_8080``) with GT911 capacitive touch on Flexcomm2 I2C.
* **MIDI UART**: ``flexcomm2_lpuart2`` on Arduino header D0 (RX) and D1 (TX)
  at 31,250 baud (``midi0``).
* **Shell / Console**: ``flexcomm4_lpuart4`` on MCU-Link USB VCOM
  (115,200 8N1).
* **5-Pin DIN Interface**: Requires an opto-isolated MIDI IN circuit and a
  3.3 V-compatible buffered MIDI OUT stage. Do not connect 5 V-only Arduino
  MIDI shields directly to 3.3 V MCX I/O pins.

Building and Flashing
*********************

``BOARD`` (``frdm_mcxn947/mcxn947/cpu0``) and ``SHIELD``
(``lcd_par_s035_8080``) are defaulted in ``CMakeLists.txt``:

.. code-block:: console

   west build -p always
   west flash

Author and Credits
******************

* **Application and zephyr-midi driver**: Jan-Willem Smaal <usenet@gispen.org>
* **midi2 library**: Saulo Verissimo (``https://github.com/sauloverissimo/midi2``),
  which implements the UMP SysEx7 processing, MIDI-CI message framing, and
  typed MIDI-CI dispatch used by this application.
* **LVGL**: LVGL LLC and contributors (``https://lvgl.io``).

Licence
*******

This application is licensed under the Apache License 2.0 (see ``LICENSE``).
External modules and libraries retain their own licences:

* **midi2** (Saulo Verissimo): MIT Licence.
* **LVGL**: MIT Licence.
* **Zephyr RTOS**: Apache License 2.0 (and third-party component licences
  as documented in the Zephyr tree).
* **zephyr-midi**: Apache License 2.0.
