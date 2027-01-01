# Security

Please report security problems privately, using **Security > Report a vulnerability** on this
repository's GitHub page, not in a public issue.

This is alpha firmware, and some limits are part of the design:

- **Apps are not isolated.** The chip has no memory protection between apps, so any app you install can
  read or change anything on the device. Only install apps you trust.
- **Saved passwords are not encrypted.** Someone holding your device, or a copy of its flash, can read
  the Wi-Fi password.
- **Home network updates use plain HTTP** and are accepted only from private addresses. Do not run the
  update server on a network you do not trust.

In code: never log passwords, tokens or full web addresses, and never write credentials to the SD card.

Never post a flash backup. It contains your Wi-Fi password.
