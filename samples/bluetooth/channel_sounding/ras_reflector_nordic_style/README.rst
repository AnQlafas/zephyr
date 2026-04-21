.. zephyr:code-sample:: ble_cs_ras_reflector_nordic_style
   :name: Channel Sounding RAS Reflector Nordic Style
   :relevant-api: bt_gap bluetooth

   Expose Channel Sounding reflector data through the Bluetooth Ranging Service
   using an application flow modeled after Nordic's reflector sample.

Overview
********

This sample configures the local device as a Bluetooth LE Channel Sounding reflector and
advertises the Bluetooth Ranging Service (RAS).

When the controller reports Channel Sounding results, the RAS responder stores complete
ranging-data procedures and exposes them over GATT using the RAS characteristics.
That makes the sample suitable for peers that expect the RAS profile instead of the simple
custom GATT transport used by the :zephyr:code-sample:`ble_cs` connected Channel Sounding sample.

Compared to :zephyr:code-sample:`ble_cs_ras_reflector`, this sample keeps a
runtime flow closer to Nordic's reflector sample: it waits for a connection,
applies Channel Sounding default settings, waits for the peer-driven CS config
complete callback, and then applies procedure parameters.

Android / Pixel Initiator Notes
*******************************

For Android initiators such as a Pixel phone using the Bluetooth Ranging Service,
build the sample with the extra configuration fragment
:zephyr_file:`samples/bluetooth/channel_sounding/ras_reflector_nordic_style/pixel_android.conf`.

That fragment enables:

* bonding
* settings persistence
* flash-backed settings storage
* host-side support for storing two antenna paths in RAS procedure data

This matches the main Android-facing requirements that Nordic carries in its
separate Android-specific sample configuration.

Note that controller-specific Channel Sounding antenna configuration remains
board and controller implementation dependent. If a target controller needs
additional vendor-specific settings to expose two antenna paths, those must be
provided by the board or controller integration for that platform.

Requirements
************

* A board with Bluetooth LE and Channel Sounding support
* A controller that supports the Channel Sounding feature
* A peer initiator that understands the RAS profile

Building and Running
********************

Build the sample in the usual Zephyr way, for example:

.. zephyr-app-commands::
   :zephyr-app: samples/bluetooth/channel_sounding/ras_reflector_nordic_style
   :board: nrf54l15dk/nrf54l15/cpuapp
   :goals: build flash
   :compact:

To target an Android / Pixel initiator, add the extra configuration file:

.. code-block:: shell

   west build -b <board> samples/bluetooth/channel_sounding/ras_reflector_nordic_style \
     -- -DEXTRA_CONF_FILE=pixel_android.conf

When a peer connects and configures Channel Sounding, the sample enables reflector-side
procedure handling and serves ranging data through the built-in RRSP service.

Upstream Status Note
********************

This sample demonstrates the upstream Zephyr source-side port of RAS and a
Nordic-style application flow. Real hardware execution on specific targets such
as `nrf54l15dk/nrf54l15/cpuapp` still depends on controller-side Channel
Sounding support being available in upstream Zephyr for that board.
