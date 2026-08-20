.. _one_way_mode:

One-Way (Unidirectional) UDP Mode
=================================

Standard ``iperf3`` tests require a bidirectional TCP control connection
between the client and server to exchange test parameters, synchronize start
and end times, and retrieve server-side measurement results.

In certain network environments, communication is strictly **unidirectional**
from host A to host B—meaning B cannot send any IP packets (not even TCP ACKs)
back to A. Common scenarios include:

* **Data diodes** and hardware unidirectional security gateways
* **Simplex optical fiber taps / splitters**
* **Satellite downlink / broadcast channels**
* **Strict firewall / security policies** blocking all return traffic

To support active throughput and packet-loss testing across such links, ``iperf3``
provides a dedicated **One-Way UDP Mode** via the ``--one-way`` flag.

Overview
--------

In one-way mode:

1. **No TCP Control Connection:** The client never attempts a TCP connection.
   The server listens exclusively on the UDP test port.
2. **Blind Parameter Negotiation:** The client announces test settings (block
   size, duration, volume, etc.) by transmitting a burst of redundant ``INIT``
   control datagrams over UDP.
3. **Local State Machine:** Both endpoints drive their own state machines
   independently without state ping-pong.
4. **Server-Side Measurement:** Throughput, packet loss, and jitter are measured
   and displayed **exclusively on the receiver (server B)**.
5. **Client-Side Reporting:** The sender (client A) prints only its local
   transmission statistics along with a notice reminding the user that
   reception metrics appear on the server.

Usage & Examples
----------------

Server Invocation
^^^^^^^^^^^^^^^^^

Start the server in one-way mode on the default port (5201) or a custom port:

.. code-block:: console

   # Default UDP port 5201
   iperf3 -s --one-way

   # Custom UDP port
   iperf3 -s --one-way -p 5210

The server immediately binds the UDP port and waits for incoming ``INIT``
datagrams. When a test finishes, the server prints the final report and
automatically returns to the waiting state to serve subsequent tests.

Client Invocation
^^^^^^^^^^^^^^^^^

Run the client with ``-u`` (or ``--udp``) and ``--one-way``:

.. code-block:: console

   # Basic test at default UDP rate (1 Mbit/sec) for 10 seconds
   iperf3 -c 192.0.2.2 -u --one-way

   # Wire-speed / unlimited bitrate test for 10 seconds
   iperf3 -c 192.0.2.2 -u --one-way -b 0 -t 10

   # Target 500 Mbit/sec with 8 KB block size and 1-second reporting intervals
   iperf3 -c 192.0.2.2 -u --one-way -b 500M -l 8192 -i 1 -t 15

   # Transmit a specific volume (e.g., 500 MBytes) instead of timed duration
   iperf3 -c 192.0.2.2 -u --one-way -b 0 -n 500M

.. note::

   Like standard ``iperf3`` UDP tests, the default target bitrate is
   **1 Mbit/sec**. To test full link capacity (wire speed), you must
   explicitly pass **``-b 0``** on the client.

Protocol Sequence & Timings
---------------------------

The one-way protocol operates in three successive phases:

1. **INIT Burst (Startup & Negotiation):**
   The client generates a unique 36-character UUID test cookie and transmits
   **10 redundant INIT datagrams** spaced **100 ms apart** (total duration ≈ 1 second).
   This serves two purposes:
   * Redundancy ensures the server receives the test parameters even under
     high packet-loss conditions.
   * The 1-second transmission window provides a startup delay allowing the
     server to allocate buffers, configure timers, and bind the incoming stream.
   The server uses the first valid ``INIT`` datagram received and deduplicates
   subsequent identical datagrams by matching the test cookie.

2. **Data Transmission Phase:**
   The client transmits regular UDP data datagrams paced according to ``-b``,
   ``-t``, ``-n``, or ``-k``. Each data datagram carries the standard 12-byte
   ``iperf3`` payload header (seconds, microseconds, and 64-bit sequence
   counter). The server measures arrivals, calculates jitter using RFC 3550
   exponential moving averages, and tracks packet loss via sequence counter gaps.

3. **END Burst & Teardown:**
   When the client reaches its test limit (duration or byte/block count), it
   transmits **5 redundant END datagrams** spaced **100 ms apart**, prints its
   local send-side summary, and exits.
   The server terminates the test upon receiving the first valid ``END``
   datagram carrying the active test cookie, outputs the receiver report, and
   resets its listener.

4. **Server Idle Timeout Fallback:**
   If all ``END`` datagrams are lost in transit, the server's dedicated
   **2-second idle timeout** (``ONEWAY_IDLE_TIMEOUT_USECS = 2000000``) detects
   the cessation of traffic, finalizes the test cleanly, and prints the summary.

Sequence Diagram
----------------

::

   Client (Host A)                               Server (Host B)
      [Sender]                                      [Receiver]
         |                                              |
         |  --- (1) INIT datagram #1 (JSON params) -->  |  [Server receives INIT]
         |  --- (2) INIT datagram #2 (JSON params) -->  |  [Configures parameters]
         |      ... [10 INITs total @ 100ms]            |  [Deduplicates by cookie]
         |  --- (10) INIT datagram #10 -------------->  |
         |                                              |
         |  ==========================================  |  [Data phase begins]
         |  == (3) UDP Data Stream (Paced) ==========>  |  [Calculates throughput,
         |  == (Payload: sec, usec, seq_number) =====>  |   loss, jitter]
         |  ==========================================  |
         |                                              |
         |  [Client limit reached (-t / -n)]            |
         |  --- (4) END datagram #1 ----------------->  |  [Server receives END]
         |  --- (5) END datagram #2 ----------------->  |  [Calculates final stats]
         |      ... [5 ENDs total @ 100ms]              |  [Displays receiver report]
         |                                              |  [Returns to listening]
         |  [Displays send-side stats]                  |
         |  [Exits cleanly]                             |

Wire Datagram Formats
---------------------

All one-way control datagrams share an 8-byte big-endian header followed by the
37-byte test cookie (45 bytes base control header):

Control Header Format
^^^^^^^^^^^^^^^^^^^^^

+------------------+---------------+-------------+----------------------------------------------+
| Field            | Type / Size   | Value       | Description                                  |
+==================+===============+=============+==============================================+
| ``magic``        | uint32 (4 B)  | 0x31503357  | ASCII ``"1P3W"`` (One-Way Protocol Magic)    |
+------------------+---------------+-------------+----------------------------------------------+
| ``version``      | uint8  (1 B)  | 1           | Protocol Version (``ONEWAY_VERSION = 1``)    |
+------------------+---------------+-------------+----------------------------------------------+
| ``type``         | uint8  (1 B)  | 1 or 2      | ``1`` = ``ONEWAY_TYPE_INIT``,                |
|                  |               |             | ``2`` = ``ONEWAY_TYPE_END``                  |
+------------------+---------------+-------------+----------------------------------------------+
| ``reserved``     | uint8  (1 B)  | 0           | Reserved for future alignment / extensions   |
+------------------+---------------+-------------+----------------------------------------------+
| ``cookie_len``   | uint8  (1 B)  | 37          | Length of the cookie field (``COOKIE_SIZE``) |
+------------------+---------------+-------------+----------------------------------------------+
| ``cookie``       | char[] (37 B) | UUID string | 36-char ASCII UUID + terminating ``\0``      |
+------------------+---------------+-------------+----------------------------------------------+

INIT Datagram Payload
^^^^^^^^^^^^^^^^^^^^^

For ``type == 1`` (``INIT``), the 45-byte control header is immediately followed
by:

+------------------+---------------+-------------+----------------------------------------------+
| Field            | Type / Size   | Value       | Description                                  |
+==================+===============+=============+==============================================+
| ``json_len``     | uint32 (4 B)  | Length in B | Byte length of the JSON string incl. ``\0``  |
+------------------+---------------+-------------+----------------------------------------------+
| ``json_params``  | char[] (var)  | JSON text   | NUL-terminated JSON parameter string         |
|                  |               |             | (max ``MAX_PARAMS_JSON_STRING`` = 8192 bytes)|
+------------------+---------------+-------------+----------------------------------------------+

The JSON parameter string contains the standard serialized ``iperf3`` settings
(such as ``"udp": true``, ``"len": 1460``, ``"duration": 10``, ``"omit": 0``).

END Datagram Payload
^^^^^^^^^^^^^^^^^^^^

For ``type == 2`` (``END``), there is no trailing payload. The datagram length is
exactly 45 bytes (8-byte header + 37-byte cookie).

Disambiguation between Data and Control Packets
^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^

Data datagrams begin with a 12-byte payload header consisting of timestamps
(``sec``, ``usec``) and packet sequence numbers. A datagram is recognized as an
``END`` control message only if:

1. The first 4 bytes match ``ONEWAY_MAGIC`` (``0x31503357``).
2. The 5th byte matches ``ONEWAY_VERSION`` (``1``).
3. The 6th byte matches ``ONEWAY_TYPE_END`` (``2``).
4. The 37-byte cookie exactly matches the active session cookie.

The probability of a random data packet payload header colliding with this
45-byte signature is practically zero (less than :math:`2^{-360}`).

Limitations & Incompatible Options
----------------------------------

Because one-way mode operates without a return control channel, certain features
are fundamentally unsupported and will produce an explicit error during argument
parsing:

* **Protocol:** UDP only. The client must supply ``-u`` / ``--udp``. TCP and
  SCTP are rejected.
* **Parallel Streams:** ``-P`` / ``--parallel`` > 1 is rejected. Tests use a
  single UDP stream directed to the server port.
* **Reverse & Bidirectional Modes:** ``-R`` (``--reverse``) and ``--bidir`` are
  rejected.
* **Authentication:** RSA/password authentication (``--username``,
  ``--rsa-public-key-path``, etc.) is rejected.
* **Server Output Retrieval:** ``--get-server-output`` is rejected.

Example Session
---------------

Server Terminal (Host B: 192.0.2.2)
^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^

.. code-block:: console

   $ iperf3 -s --one-way
   -----------------------------------------------------------
   Server listening on 5201 (test #1)
   -----------------------------------------------------------
   [  3] local 192.0.2.2 port 5201 connected to 192.0.2.1 port 51037
   [ ID] Interval           Transfer     Bitrate         Jitter    Lost/Total Datagrams
   [  3]   0.00-1.00   sec  11.9 MBytes  99.8 Mbits/sec  0.024 ms  0/8550 (0%)  
   [  3]   1.00-2.00   sec  12.0 MBytes   100 Mbits/sec  0.019 ms  0/8571 (0%)  
   [  3]   2.00-3.00   sec  11.9 MBytes  99.8 Mbits/sec  0.022 ms  0/8550 (0%)  
   [  3]   3.00-4.00   sec  12.0 MBytes   100 Mbits/sec  0.018 ms  0/8571 (0%)  
   [  3]   4.00-5.00   sec  11.9 MBytes  99.8 Mbits/sec  0.021 ms  0/8550 (0%)  
   - - - - - - - - - - - - - - - - - - - - - - - - -
   [ ID] Interval           Transfer     Bitrate         Jitter    Lost/Total Datagrams
   [  3]   0.00-5.00   sec  59.7 MBytes  99.9 Mbits/sec  0.021 ms  0/42792 (0%)  receiver
   -----------------------------------------------------------
   Server listening on 5201 (test #2)
   -----------------------------------------------------------

Client Terminal (Host A: 192.0.2.1)
^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^

.. code-block:: console

   $ iperf3 -c 192.0.2.2 -u --one-way -b 100M -t 5
   [  3] local 192.0.2.1 port 51037 connected to 192.0.2.2 port 5201
   [ ID] Interval           Transfer     Bitrate         Total Datagrams
   [  3]   0.00-1.00   sec  12.0 MBytes   101 Mbits/sec  8571  
   [  3]   1.00-2.00   sec  11.9 MBytes  99.8 Mbits/sec  8550  
   [  3]   2.00-3.00   sec  12.0 MBytes   100 Mbits/sec  8571  
   [  3]   3.00-4.00   sec  11.9 MBytes  99.8 Mbits/sec  8550  
   [  3]   4.00-5.00   sec  12.0 MBytes   100 Mbits/sec  8571  
   - - - - - - - - - - - - - - - - - - - - - - - - -
   [ ID] Interval           Transfer     Bitrate         Jitter    Lost/Total Datagrams
   [  3]   0.00-5.00   sec  59.7 MBytes   100 Mbits/sec  0.000 ms  0/42813 (0%)  sender
   [  3]   0.00-5.00   sec  0.00 Bytes  0.00 bits/sec  0.000 ms  0/0 (0%)  receiver
   Notice (one-way mode): measured throughput and drop count are reported by the server only.

   iperf Done.
