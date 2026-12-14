#!/bin/bash


# set the directory
cd ~/

echo "HealthTRAC Hub Setup"

$hotspot_password
echo "Enter hotspot password"
read hotspot_password
echo "Hotspot password: $hotspot_password"
sleep 1

echo "Updating APT packages:"
sudo apt update
sudo apt upgrade -y

echo "Installing required APT packages"
sudo apt install -y btop git neovim tmux
sudo apt install -y chrony liblgpio-dev python3-dev swig

echo "Installing uv"
curl -LsSf https://astral.sh/uv/install.sh | sh

echo "Setting up NTP server"
# TODO: Update the network address for use on the hotspot
echo "allow 10.42.0" | sudo tee -a /etc/chrony/chrony.conf
sudo systemctl restart chronyd.service

echo "Cloning project repository"
git clone "https://github.com/hudakdesign/healthTRAC"
cd healthTRAC
# for now switch to the development branch too
git fetch origin development
git checkout development

# echo "Creating python environment"
# python -m venv .venv
# source .venv/bin/activate

# echo "Installing required PIP packages"
# pip install -r requirements.txt

echo "Setting up systemd service"
sudo cp /home/healthtrac/healthTRAC/setup/healthtrac_hub.service /lib/systemd/system/healthtrac_hub.service
sudo chmod 644 /lib/systemd/system/healthtrac_hub.service
sudo systemctl daemon-reload
sudo systemctl enable healthtrac_hub.service
sudo systemctl start healthtrac_hub.service

echo "Setting up hotspot"
INTERFACE_NAME="wlan0"
SSID="HealthTRAC-Hub"
CON_NAME=$SSID
sudo nmcli device wifi hotspot ifname $INTERFACE_NAME con-name $CON_NAME ssid $SSID password $hotspot_password
sudo nmcli con mod $CON_NAME 802-11-wireless-security.proto rsn
sudo nmcli con mod $CON_NAME 802-11-wireless-security.pmf disable
# sudo nmcli con mod $CON_NAME ipv4.method manual
# sudo nmcli con mod $CON_NAME ipv4.addresses "10.10.1.1/24"
sudo nmcli con mod $CON_NAME autoconnect yes
sudo nmcli con down $CON_NAME
sudo nmcli con up $CON_NAME

echo "DONE!"