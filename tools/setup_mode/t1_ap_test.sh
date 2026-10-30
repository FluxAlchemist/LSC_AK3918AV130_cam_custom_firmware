#!/bin/sh
# t1_ap_test.sh — hardware test T1 (docs/sd_card_ap_setup.md): does our static
# hostapd bring up a working access point on the ATBM6x3x, and can a phone join
# it and get a DHCP lease?
#
# Turning wlan0 into an AP drops the camera off the home WiFi (and any telnet
# session), so this runs detached for SECS seconds, logs to /tmp/t1/t1.log, then
# puts STA mode back by itself (wpa_supplicant + udhcpc, with a driver reload as
# a fallback). Nothing persistent is changed: a power cycle also restores normal.
#
# Expects hostapd + hostapd_cli in /tmp/t1/. Start it detached:
#   setsid sh /tmp/t1/t1_ap_test.sh 240 'passphrase' </dev/null >/dev/null 2>&1 &
PATH=$PATH:/bin:/sbin:/usr/bin:/usr/sbin
SECS=${1:-240}
PSK=$2
D=/tmp/t1
LOG=$D/t1.log
WPA_CONF=/etc/config/wpa_supplicant.conf
AP_IP=172.14.10.1

log() { echo "[$(cut -d' ' -f1 /proc/uptime)] $*" >> $LOG; }

[ ${#PSK} -ge 8 ] || { echo "passphrase must be 8+ chars"; exit 1; }
: > $LOG
log "T1 start, AP for ${SECS}s"
log "before: $(ifconfig wlan0 | grep 'inet addr')"

cat > $D/hostapd.conf <<EOF
interface=wlan0
driver=nl80211
ctrl_interface=$D/ctrl
ssid=LSC-T1-test
hw_mode=g
channel=6
ieee80211n=1
wmm_enabled=1
wpa=2
wpa_key_mgmt=WPA-PSK
rsn_pairwise=CCMP
wpa_passphrase=$PSK
EOF
# No router/DNS options: phones then treat it as a local-only network and stay joined.
cat > $D/udhcpd.conf <<EOF
start 172.14.10.10
end 172.14.10.50
interface wlan0
lease_file $D/udhcpd.leases
option subnet 255.255.255.0
option lease 600
EOF
touch $D/udhcpd.leases

# --- AP up ---
killall wpa_supplicant udhcpc 2>/dev/null
sleep 2
ifconfig wlan0 $AP_IP netmask 255.255.255.0 up
$D/hostapd -t -d $D/hostapd.conf > $D/hostapd.log 2>&1 &
HPID=$!
sleep 5
ifconfig wlan0 $AP_IP netmask 255.255.255.0 up
udhcpd -f $D/udhcpd.conf > $D/udhcpd.log 2>&1 &
UPID=$!
if kill -0 $HPID 2>/dev/null; then log "hostapd running (pid $HPID)"; else log "hostapd EXITED early"; fi
grep -E 'AP-ENABLED|AP-DISABLED|Could not|Failed|failed|nl80211: Driver does not' $D/hostapd.log | head -20 >> $LOG

# --- watch ---
END=$(( $(cut -d. -f1 /proc/uptime) + SECS ))
MAXSTA=0
while [ $(cut -d. -f1 /proc/uptime) -lt $END ]; do
    kill -0 $HPID 2>/dev/null || { log "hostapd died"; break; }
    STA=$($D/hostapd_cli -p $D/ctrl all_sta 2>/dev/null | grep -cE '^[0-9a-f]{2}(:[0-9a-f]{2}){5}$')
    [ "$STA" -gt "$MAXSTA" ] && MAXSTA=$STA
    log "stations=$STA leases: $(dumpleases -f $D/udhcpd.leases 2>/dev/null | tail -n +2 | awk '{print $2}' | tr '\n' ' ')"
    sleep 5
done
log "max stations seen: $MAXSTA"
grep -E 'AP-STA-CONNECTED|AP-STA-DISCONNECTED|EAPOL-4WAY-HS-COMPLETED|entropy' $D/hostapd.log | head -20 >> $LOG

# --- back to STA ---
kill $UPID 2>/dev/null
kill $HPID 2>/dev/null
sleep 3
kill -9 $HPID 2>/dev/null
ifconfig wlan0 0.0.0.0

sta_up() {
    wpa_supplicant -Dnl80211 -i wlan0 -c $WPA_CONF -B
    udhcpc -i wlan0 -x hostname:IPCamera > /dev/null 2>&1 &
    n=0
    while [ $n -lt 60 ]; do
        ifconfig wlan0 | grep -q 'inet addr' && return 0
        sleep 2; n=$((n + 2))
    done
    return 1
}
if sta_up; then
    log "STA back: $(ifconfig wlan0 | grep 'inet addr')"
else
    log "STA failed, reloading the WiFi driver"
    killall wpa_supplicant udhcpc 2>/dev/null
    rmmod atbm6x3x_wifi_usb
    insmod /usr/modules/atbm6x3x_wifi_usb.ko wifi_bt_comb=1 atbm_printk_mask=0
    sleep 3
    ifconfig wlan0 up
    if sta_up; then log "STA back after reload: $(ifconfig wlan0 | grep 'inet addr')"
    else log "STA still down: power-cycle the camera"; fi
fi
log "T1 done"
