#!/bin/sh
# main.sh — init for the clean APP image (docs/sd_card_ap_setup.md §3.6).
#
# ROOTFS (never reflashed) mounts APP on /usr and CONFIG on /etc/config, then
# rc.local runs /usr/sbin/main.sh in the background. Everything after that is
# this script. It replaces the whole stock chain (main.sh -> service.sh ->
# ethernet.sh/wifi_driver.sh -> vendor watchdog -> anyka_ipc): no Tuya, no SD
# auto-upgrade, no AP hook, no factory-file gate, no shadow copying, no
# drop_caches loop.
#
# Output goes to the console (UART), like the stock chain's did.
PATH=/bin:/sbin:/usr/bin:/usr/sbin
HW_INI=/usr/local/_ht_hw_settings.ini
SETUP_CONF=/etc/config/ak_setup.conf
WPA_CONF=/etc/config/wpa_supplicant.conf
LED=/sys/class/leds/state_led

log() { echo "main.sh: $*"; }

# --- 1. Hardware watchdog, before anything slow ---
# The vendor /usr/bin/watchdog opens /dev/watchdog O_RDWR, never sets a timeout
# (driver default), and sends WDIOC_KEEPALIVE once per second from its main loop
# (disassembly 2026-10-30). Any write other than 'V' is a keepalive too, so a
# shell loop holding the fd open does the same job. It never writes 'V' (magic
# close): if this loop dies, the hardware watchdog resets the board, as it would
# if the vendor daemon died. Busybox's own `watchdog` applet is not used because
# it sets its own timeout and writes 'V' when it gets a fatal signal.
if [ -c /dev/watchdog ]; then
    (
        exec 3>/dev/watchdog || { echo "main.sh: cannot open /dev/watchdog"; exit 1; }
        while :; do
            printf 1 >&3
            sleep 1
        done
    ) &
    # sd_update.sh kills it to force a reset when reboot -f doesn't work.
    echo $! > /tmp/wdt_feeder.pid
    log "watchdog feeder started (pid $!)"
else
    log "no /dev/watchdog, not feeding"
fi

# --- 2. Kernel settings and bounded logging ---
echo 4 > /proc/sys/kernel/printk
echo 2048 > /proc/sys/vm/min_free_kbytes
# Same bounds as stock: 200 KB x 3 rotated files in /var (tmpfs).
syslogd -D -n -O /var/log/messages -s 200 -b 3 &
klogd -n &
ifconfig lo 127.0.0.1

# ini reader, copied from stock ethernet.sh (first key matching the regex wins).
read_ini_file()
{
    RESULT=`awk -F '=' '/\['$2'\]/{a=1}a==1&&$1~/'$3'/{print $2;exit}' $1`
    echo $RESULT
}

# key=value from /etc/config/ak_setup.conf (written by the setup page), else $2.
setup_opt()
{
    v=`sed -n "s/^$1=//p" $SETUP_CONF 2>/dev/null | tail -n 1`
    echo ${v:-$2}
}

led() # on | off | blink OFF_MS ON_MS
{
    [ -d $LED ] || return
    case $1 in
        on)    echo none > $LED/trigger; echo 1 > $LED/brightness ;;
        off)   echo none > $LED/trigger; echo 0 > $LED/brightness ;;
        blink) echo 1 > $LED/brightness; echo timer > $LED/trigger
               echo $2 > $LED/delay_off; echo $3 > $LED/delay_on ;;
    esac
}

# --- 3. Drivers (stock main.sh order) ---
insmod /usr/modules/ak_rtc.ko
adjust_base_on_timer=`cat /sys/devices/platform/rtc/ak_rtc/adjust_base_on_timer`
echo 0 > /sys/devices/platform/rtc/ak_rtc/adjust_base_on_timer
hwclock -s
echo $adjust_base_on_timer > /sys/devices/platform/rtc/ak_rtc/adjust_base_on_timer

insmod /usr/modules/ak_pwm_char.ko
insmod /usr/modules/ak_saradc.ko
insmod /usr/modules/ak_i2c.ko
if test -e "/usr/modules/ak_efuse.ko" ; then
    insmod /usr/modules/ak_efuse.ko
fi
insmod /usr/modules/ak_pcm.ko
insmod /usr/modules/ak_gpio_keys.ko
insmod /usr/modules/ak_ion.ko
insmod /usr/modules/ak_leds.ko
led blink 500 500
# SD card drivers stay loaded so the card can be mounted by hand for recovery.
insmod /usr/modules/mmc_core.ko
insmod /usr/modules/mmc_block.ko
insmod /usr/modules/ak_mci.ko
insmod /usr/modules/exfat.ko
insmod /usr/modules/ak_uio.ko
insmod /usr/modules/loop.ko

# --- 3b. SD-card update/recovery (sd_update.sh, before anything else is busy) ---
# Only when the card has an /ak_update/ folder. The updater runs from /tmp
# because flashing APP overwrites /usr; it returns unless it flashed (then it
# reboots). The card is unmounted again afterwards: nothing else needs it, and
# hand power cycles leave a mounted FAT dirty.
n=0
while [ ! -b /dev/mmcblk0 ] && [ $n -lt 4 ]; do sleep 0.5; n=$((n + 1)); done
if [ -b /dev/mmcblk0 ] && sh /usr/sbin/tf_mount.sh && [ -d /mnt/ak_update ]; then
    log "SD /ak_update/ found, running sd_update.sh"
    mkdir -p /tmp/ak_update
    cp /usr/sbin/sd_update.sh /usr/bin/flash_tool /tmp/ak_update/
    sh /tmp/ak_update/sd_update.sh
fi
# A release card (ak_setup/payload/) whose payload differs from this image's:
# card_update.sh builds a new image on the camera from this unit's own files and
# flashes it (it restarts; it returns only when there is nothing to do or it
# refused). setup.sh's verify step refuses images where this call is missing or
# comes after the sensor driver: keep it here.
if [ -d /mnt/ak_setup/payload ]; then
    cp /usr/sbin/card_update.sh /tmp/ && sh /tmp/card_update.sh
fi
umount /mnt 2>/dev/null

# Per-unit sensor script (stock): ak_isp, sensor, venc modules + /tmp/sensor_isp.conf.
sh /usr/sbin/sensor_driver.sh
# ak_npu.ko is not loaded: nothing uses the NPU without anyka_ipc.

PTZ_SUPPORT=$(awk -F'=' '/ptz_support = / {print $2}' $HW_INI)
if test "$PTZ_SUPPORT" -eq 1 2>/dev/null; then
    insmod /usr/modules/ak_motor.ko
fi
NET_MODE=$(awk -F'=' '/net_mode = / {print $2}' $HW_INI)
if test "$NET_MODE" -gt 0 2>/dev/null; then
    insmod /usr/modules/ak_eth.ko
    ifconfig eth0 up
    if test ! -f "/etc/config/mac.txt" ; then
        cat /sys/class/net/eth0/address > /etc/config/mac.txt
    else
        cat /etc/config/mac.txt | xargs -i /sbin/ifconfig eth0 hw ether {}
    fi
fi

# --- 4. WiFi chip + driver (stock ethernet.sh install() + wifi_driver.sh sta) ---
WIFI_PWR_GPIO=$(read_ini_file $HW_INI wifi wifi_power_gpio)
WIFI_PWR_GPIO_LEVEL=$(read_ini_file $HW_INI wifi wifi_power_gpio_level)
WIFI_RST_GPIO=$(read_ini_file $HW_INI wifi wifi_reset_gpio)
WIFI_RST_GPIO_LEVEL=$(read_ini_file $HW_INI wifi wifi_reset_gpio_level)

gpio_out() # gpio value (stock: -1 = not wired; 0 is a real pin)
{
    [ -f /sys/class/gpio/gpio$1/direction ] || echo $1 > /sys/class/gpio/export
    echo out > /sys/class/gpio/gpio$1/direction
    echo $2 > /sys/class/gpio/gpio$1/value
}

wifi_repower()
{
    if [ "$WIFI_PWR_GPIO" != "-1" ]; then
        if [ "$WIFI_PWR_GPIO_LEVEL" = "1" ]; then gpio_out $WIFI_PWR_GPIO 0; else gpio_out $WIFI_PWR_GPIO 1; fi
        sleep 0.1
        gpio_out $WIFI_PWR_GPIO $WIFI_PWR_GPIO_LEVEL
    fi
    if [ "$WIFI_RST_GPIO" != "-1" ]; then
        if [ "$WIFI_RST_GPIO_LEVEL" = "1" ]; then gpio_out $WIFI_RST_GPIO 0; else gpio_out $WIFI_RST_GPIO 1; fi
        sleep 0.1
        gpio_out $WIFI_RST_GPIO $WIFI_RST_GPIO_LEVEL
    fi
}

insmod /usr/modules/cfg80211.ko
insmod /usr/modules/usb-common.ko
insmod /usr/modules/usbcore.ko
insmod /usr/modules/ak_hcd.ko
for i in 1 2 3; do
    wifi_repower
    rmmod atbm6x3x_wifi_usb 2>/dev/null
    insmod /usr/modules/atbm6x3x_wifi_usb.ko wifi_bt_comb=1 atbm_printk_mask=0
    sleep 3
    if ifconfig -a | grep -q wlan0; then
        ifconfig wlan0 up
        log "wlan0 up (try $i)"
        break
    fi
    log "wifi device not found, try again ($i)"
done

# --- 5. Network: WPA + DHCP, kept alive ---
# Device name (ak_setup.conf hostname=, set on the setup page as IPC-<name>): sent
# as the DHCP host name, which is what routers show, and used as the system
# hostname. Checked again here: letters, digits and '-', 1-63, no '-' at either end.
NAME=$(setup_opt hostname IPCamera)
case $NAME in ""|-*|*-|*[!A-Za-z0-9-]*) log "bad hostname '$NAME', using IPCamera"; NAME=IPCamera ;; esac
[ ${#NAME} -le 63 ] || NAME=IPCamera
hostname $NAME
# udhcpc retries on its own forever; the loop restarts wpa_supplicant or udhcpc
# if either exits, and drives the LED (blink = no IP, on = connected).
net_keepalive()
{
    while :; do
        if [ -f $WPA_CONF ] && ! pidof wpa_supplicant > /dev/null; then
            log "starting wpa_supplicant"
            wpa_supplicant -Dnl80211 -i wlan0 -c $WPA_CONF -B
        fi
        if ! pidof udhcpc > /dev/null; then
            udhcpc -i wlan0 -x hostname:$NAME > /dev/null 2>&1 &
        fi
        if ifconfig wlan0 2>/dev/null | grep -q 'inet addr'; then
            [ "$state" = up ] || { log "network up: $(ifconfig wlan0 | grep 'inet addr')"; led on; state=up; }
        else
            [ "$state" = down ] || { led blink 500 500; state=down; }
        fi
        sleep 10
    done
}
[ -f $WPA_CONF ] || log "no $WPA_CONF: WiFi not configured"
net_keepalive &

# --- 5b. Boot status on the card (camera_status.txt) ---
# Only when the card is one of ours (has ak_update/ or ak_setup/): after 60 s,
# then every 30 s until the network is up (max ~5 min), write what the network
# is doing, so a camera that never shows up on the LAN can be diagnosed by
# reading the card on a PC. Never contains the WiFi password. Mounted only for
# the write itself (hand power cycles leave a mounted FAT dirty).
boot_status()
{
    F=/tmp/camera_status.txt
    ip=$(ifconfig wlan0 2>/dev/null | sed -n 's/.*inet addr:\([0-9.]*\).*/\1/p')
    ws=$(wpa_cli -i wlan0 status 2>/dev/null)
    st=$(echo "$ws" | sed -n 's/^wpa_state=//p')
    want=$(sed -n 's/^[[:space:]]*ssid=//p' $WPA_CONF 2>/dev/null | head -n 1)
    scan=""
    if [ -z "$ip" ] && [ -n "$ws" ]; then
        wpa_cli -i wlan0 scan > /dev/null 2>&1; sleep 4
        scan=$(wpa_cli -i wlan0 scan_results 2>/dev/null | tail -n +2)
    fi
    # ssid= in the conf is hex (setupd) or "quoted"; compare in the same form.
    seen=""
    case $want in
        \"*) w=${want#\"}; w=${w%\"}; echo "$scan" | cut -f5 | grep -qxF "$w" && seen=yes ;;
        ?*)  echo "$scan" | cut -f5 | while read -r s; do
                 [ "$(printf '%s' "$s" | hexdump -v -e '/1 "%02x"')" = "$want" ] && echo yes
             done | grep -q yes && seen=yes ;;
    esac
    if [ -n "$ip" ]; then verdict="OK: on the network as $ip"
    elif [ ! -f $WPA_CONF ]; then verdict="no WiFi configured (/etc/config/wpa_supplicant.conf missing)"
    elif [ -z "$ws" ]; then verdict="wpa_supplicant not answering (no ctrl_interface in the conf, or not running)"
    elif [ "$st" = COMPLETED ]; then verdict="joined the WiFi but got no IP address from DHCP"
    elif [ -z "$seen" ]; then verdict="configured network not seen in the scan: wrong name, out of range, or 5 GHz only (the camera is 2.4 GHz)"
    else verdict="network is visible but joining fails ($st): most likely a wrong WiFi password"; fi
    {
        echo "camera_status.txt, written by main.sh $(cut -d' ' -f1 /proc/uptime) s after boot"
        echo "result:   $verdict"
        echo "hostname: $(hostname)"
        echo "mac:      $(cat /sys/class/net/wlan0/address 2>/dev/null)"
        echo "ip:       ${ip:-none}"
        echo "gateway:  $(route -n 2>/dev/null | awk '$1 == "0.0.0.0" {print $2; exit}')"
        echo "wifi ssid configured: $want   (hex = setup page; key_mgmt $(sed -n 's/^[[:space:]]*key_mgmt=//p' $WPA_CONF 2>/dev/null | head -n 1))"
        echo "kernel:   $(cat /proc/version)"
        echo
        echo "--- wpa_cli status"
        echo "$ws" | grep -v -i -E 'passphrase|psk'
        if [ -n "$scan" ]; then
            echo; echo "--- networks seen (bssid / MHz / signal / flags / name)"; echo "$scan"
        fi
        echo; echo "--- log (wifi)"
        grep -i -E 'wlan|wpa|udhcpc|atbm|dhcp' /var/log/messages 2>/dev/null | tail -n 30
        dmesg | grep -i -E 'wlan|atbm|cfg80211' | tail -n 15
    } > $F 2>&1
    if sh /usr/sbin/tf_mount.sh; then
        if [ -d /mnt/ak_update ] || [ -d /mnt/ak_setup ]; then
            cp $F /mnt/camera_status.txt && log "wrote camera_status.txt to the card: $verdict"
            sync
        fi
        umount /mnt 2>/dev/null
    fi
    [ -n "$ip" ]
}
if [ -b /dev/mmcblk0 ]; then
    (
        sleep 60
        t=60
        until boot_status || [ $t -ge 300 ]; do sleep 30; t=$((t + 30)); done
    ) &
fi

# --- 6. Management access (default on; telnet is the recovery path) ---
# Logins use /etc/config/shadow as it is; nothing here copies over it.
if [ "$(setup_opt telnet 1)" = "1" ]; then
    telnetd
fi
if [ "$(setup_opt ftp 1)" = "1" ]; then
    tcpsvd 0 21 ftpd -w / -t 1800 &
fi
# Web interface (port 80, root's password). nice 10: it never takes CPU from
# ak_rtsp. Respawned; ak_setup.conf web=0 turns it off. `webd tls` is the
# HTTPS front on 443 (the browser only gives the Talk button the microphone
# over https); it makes its own certificate in /etc/config on first start.
if [ -x /usr/bin/webd ] && [ "$(setup_opt web 1)" = "1" ]; then
    ( while :; do nice -n 10 /usr/bin/webd; log "webd exited ($?), restarting in 5s"; sleep 5; done ) &
    ( while :; do nice -n 10 /usr/bin/webd tls; log "webd tls exited ($?), restarting in 5s"; sleep 5; done ) &
fi

# --- 7. ak_rtsp, respawned (replaces vendor watchdog + msgserver + cmdserver) ---
# Back off to 30 s if it keeps dying within 10 s of starting.
cd /
delay=2
while :; do
    start=$(cut -d. -f1 /proc/uptime)
    /usr/bin/ak_rtsp
    ret=$?
    if [ $(( $(cut -d. -f1 /proc/uptime) - start )) -lt 10 ]; then
        delay=$(( delay * 2 )); [ $delay -gt 30 ] && delay=30
    else
        delay=2
    fi
    log "ak_rtsp exited ($ret), restarting in ${delay}s"
    sleep $delay
done
