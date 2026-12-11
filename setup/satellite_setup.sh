#!/bin/bash

# Constants
SSID="netplan-wlan0-HealthTRAC-Hub"
CON_NAME=$SSID
STATIC_NETWORK_ADDRESS="10.10.1"
$static_host_address
$hotpot_password

# set directory
cd ~/

echo "HealthTRAC Satellite Setup"

# enter host address
echo "Enter host address (2-253)"
read static_host_address

# enter password for hotspot
echo "Enter hotspot password"
read hotspot_password

echo "Static IP address: $STATIC_NETWORK_ADDRESS.$static_host_address"
echo "Hotspot password: $hotspot_password"
sleep 1

# run updates
echo "Updating APT packages"
sudo apt update
sudo apt upgrade -y

# install apt reqs
echo "Installing required APT packages"
sudo apt install -y btop git neovim tmux
sudo apt install -y portaudio19-dev

echo "Installing uv"
curl -LsSf https://astral.sh/uv/install.sh | sh

# clone the project
echo "Cloning project repository"
git clone "https://github.com/hudakdesign/healthTRAC"
cd healthTRAC
# for now switch to the development branch too
git fetch origin development
git checkout development

# sync uv packages (before switching to the isolated network)
echo "Syncing packages"
uv sync

# connect to wifi
echo "Connecting to WiFi"
sudo nmcli device wifi rescan
sleep 1
sudo nmcli --wait 0 device wifi connect $SSID password $hotpot_password

# set up static ip
echo "Configuring static IP"
sudo nmcli con mod $CON_NAME ipv4.method manual ipv4.addr $STATIC_NETWORK_ADDRESS.$static_host_address

echo "Setting up systemd service"
sudo cp /home/healthtrac/healthTRAC/setup/healthtrac_satellite.service /lib/systemd/system/healthtrac_satellite.service
sudo chmod 644 /lib/systemd/system/healthtrac_satellite.service
sudo systemctl daemon-reload
sudo systemctl enable healthtrac_satellite.service
sudo systemctl start healthtrac_satellite.service

echo "DONE!"