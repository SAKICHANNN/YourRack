# Steinberg ASIO SDK interfaces

Only three unmodified interfaces (`asio.h`, `iasiodrv.h`, `asiosys.h`) from the official ASIO SDK 2.3.4, released 2025-10-15, are vendored. AURA selects GPL version 3, not the proprietary licensing alternative. Preserve `LICENSE.txt` and full `GPL-3.0.txt`. No driver implementation, installer, SDK example, or logo is bundled.

Official source: https://www.steinberg.net/developers/asiosdk-open/
Download: https://www.steinberg.net/asiosdk
Resolved archive: https://download.steinberg.net/sdk_downloads/ASIO-SDK_2.3.4_2025-10-15.zip
Archive SHA256: d5ebf0c20dd2c5f43771fd0c1418f4b361bf52434ee670097cfa6b3a335e2eca

ASIO is a trademark of Steinberg Media Technologies GmbH. No endorsement or certification is claimed. Windows driver discovery/session hosting is confined to AURA platform code; the numerical codec has no ASIO SDK/platform dependencies.
