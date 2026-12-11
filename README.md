# SolarDashboard

ESP-IDF firmware for the ESP32-2432S028 ("Cheap Yellow Display"). It provides a
local configuration portal, joins a WPA2 Wi-Fi network, and displays solar
production data from OpenDTU-onBattery.

## Setup

1. Build and flash this project using the ESP-IDF extension in VS Code.
2. Connect a phone or computer to the **SolarDashboard-Setup** Wi-Fi network.
   The setup network is open and is intended for local commissioning.
3. Open [http://192.168.4.1](http://192.168.4.1).
4. Enter the WPA2 Wi-Fi SSID and password, then the OpenDTU IPv4 address,
   username, password, and Hoymiles inverter serial number.
5. Save. The ESP32 restarts and attempts to join the configured Wi-Fi network.
   The setup access point remains available for configuration.

Settings are stored in the ESP32's NVS partition. The portal uses HTTP and is
not intended to be exposed beyond the local setup network.

## Configuration portal security

After the ESP32 successfully joins the configured WPA2 network, the
setup web page is disabled and the ESP32 remains connected to the configured
WPA2 network as a station; it does not restart the `SolarDashboard-Setup`
access point. A configuration status page remains available at the ESP32's
assigned Wi-Fi IP address. It shows the connected SSID and current IP address.

On that status page, enter the Hoymiles inverter serial number configured
during initial setup to re-enable `SolarDashboard-Setup` and the setup web page
for 10 minutes. Access ends automatically after 10 minutes or after the new
settings are saved and the device restarts. The ESP32 does not leave its
configured WPA2 network.

## Solar Overview

The 320x240 display shows inverter lifetime yield, today's yield, grid power,
and current inverter power. It polls the configured OpenDTU status endpoint
every 15 seconds using the saved username and password.

The lower graph plots inverter power using 5-minute samples across a rolling
24-hour window. The history is kept in RAM, so it starts collecting again
after a reboot and fills in over the next 24 hours.

The display also includes a string-details page with power, daily yield, and
lifetime yield for up to four inverter DC strings, plus a network page showing
the connected Wi-Fi SSID and assigned IP address. The network page has an
**Enable Web Page** button that opens the setup portal for 10 minutes. The
three pages rotate every 12 seconds; tapping the touchscreen switches pages
immediately and restarts the rotation timer.

Grid power is read from OpenDTU-onBattery's `power_meter.Power` field in the
status response. The Power Meter must be enabled and configured in OpenDTU.
If the field is absent, the screen displays `N/A` rather than estimating or
substituting inverter power.
