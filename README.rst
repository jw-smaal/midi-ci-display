MIDI-CI Patch Display (LCD-PAR-S035)
####################################

Overview
********

This Zephyr RTOS application displays the active patch name of a connected
MIDI-CI synthesiser in a large font (48 px) on an NXP ``LCD-PAR-S035``
touchscreen (480 x 320) using LVGL, and provides capacitive touch controls
over 5-pin DIN MIDI 1.0:

* **Patch screen**: Active patch title (Montserrat 48 px), synthesiser
  identity, MIDI channel, and program index, with ``< PREV`` and ``NEXT >``
  buttons transmitting MIDI 1.0 Bank Select and Program Change.
* **List screen** (``LIST``): Paginated 2 x 4 grid of ``ProgramList``
  entries with ``< PG`` / ``PG >`` navigation and direct tap-to-select.
* **Knobs screen** (``KNOBS``): Bi-directional 4-per-page tap-to-jump
  parameter sliders (``0..127``) populated from ``X-ParameterList`` and
  ``X-ProgramEdit``, synchronised via both MIDI-CI ``"command":"partial"``
  notifications and incoming MIDI 1.0 Control Change messages, with automatic
  pagination for synthesisers exposing more than 4 parameters.
* **SYNC**: Broadcasts ``Invalidate MUID`` (``0x7E``), rotates to a fresh
  random 28-bit MUID, and re-runs Discovery, Property Exchange queries, and
  subscriptions.

The interactive ``midi_ci`` Zephyr Shell remains active on the MCU-Link
serial console alongside the touchscreen interface.

Status and Limitations
**********************

This project is a work in progress. Currently, only a single MIDI-CI
synthesiser per MIDI IN / OUT pair is supported (single-peer MUID tracking;
multi-device discovery on merged MIDI buses is not yet implemented).

Modules and Libraries Used
**************************

* **zephyr-midi** (``https://github.com/jw-smaal/zephyr-midi``):
  Provides ``midi_uart`` (``<zephyr/drivers/midi.h>``), ``midi1_ump``
  (MIDI 1.0 byte-stream <-> UMP SysEx7 translation), and
  ``<zephyr/audio/midi_port.h>``.
* **midi2** by **Saulo Verissimo**
  (``https://github.com/sauloverissimo/midi2``):
  Performs the MIDI 2.0 and MIDI-CI protocol handling (``midi2_proc`` UMP
  SysEx7 fragmentation/reassembly, ``midi2_ci_msg``, and
  ``midi2_ci_dispatch``).
* **LVGL** (bundled via Zephyr's ``modules/lib/gui/lvgl``):
  Provides the 480 x 320 touchscreen UI widgets, Montserrat fonts, and GT911
  pointer input integration.

Verified Synthesisers
*********************

Tested over 5-pin DIN MIDI 1.0 on the NXP FRDM-MCXN947 against the following
KORG synthesisers:

* **KORG modwave** (firmware 2.1.8, MIDI-CI v1.1, 128-byte SysEx chunks,
  64-slot Set List, 4 dynamic per-patch Mod Knobs).
* **KORG multi/poly** (firmware 1.1.2, MIDI-CI v1.1, 128-byte SysEx chunks,
  64-slot Set List, 4 dynamic per-patch Mod Knobs).
* **KORG opsix** (firmware 3.1.2, MIDI-CI v1.1, 512-byte SysEx chunks,
  500 programs, 22 paged FM parameters with live CC + PE partial sync).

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
