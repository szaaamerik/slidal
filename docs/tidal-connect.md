<!--
SPDX-FileCopyrightText: 2026 Slidal contributors
SPDX-License-Identifier: GPL-3.0-or-later
-->

# TIDAL Connect

Use the TIDAL app on your phone to play music through Slidal on your computer.

## Set up Slidal

1. Open Slidal and sign in to TIDAL.
2. Get `cert.pem` and `key.pem` using [tidal-connect-cert-tool](https://github.com/szaaamerik/tidal-connect-cert-tool).
3. Open Settings > TIDAL Connect and turn on Enable receiver.
4. Click Browse next to Certificate and select `cert.pem`. Next to Private key, select `key.pem`.
5. Enter a Device name if you want one. Otherwise, Slidal uses your computer's name.

When you see Listening on port N, you're ready to connect. Keep Slidal open while using TIDAL Connect.

## Connect your phone

1. Connect your phone and computer to the same network.
2. Open the TIDAL app and tap the device picker.
3. Select your Slidal device.

## If it doesn't work

- Your device doesn't appear: Check that both devices are on the same network. Avoid guest Wi-Fi and check that your firewall allows Slidal.
- Slidal asks for a certificate or key: Select both files again. Make sure they came from the same run of the certificate tool.
- Slidal asks you to sign in: Sign in to TIDAL in Slidal.
- Slidal couldn't open the port: Under Advanced network settings, set Listening port to Automatic.
