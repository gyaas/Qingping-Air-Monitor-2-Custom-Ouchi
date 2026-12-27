#!/bin/sh
# Realtime state.json for Home.qml.
# Seed: latest values from the stock history DB (all items present).
# Then: tail the stock log updateValu lines for realtime changes.
# Log lines look like: # co2<data>1893<changed to>1880 (Chinese words
# between the numbers). Keys: co2, noise, tvoc, Temp, Humi, PM25, PM10.
DB=/userdata/etc/Snow2.db
LOG=/data/etc/log/$(date +%Y-%m-%d).log
TOMORROW=/data/etc/log/$(date -d "@$(( $(date +%s) + 86400 ))" +%Y-%m-%d).log
OUT=/tmp/qingping-home-state.json

latest() {
    i=0
    while [ $i -lt 20 ]; do
        v=$(sqlite3 "$DB" "select value from $1 order by timeStamp desc limit 1;" 2>/dev/null)
        if [ -n "$v" ]; then echo "$v"; return; fi
        i=$((i + 1)); sleep 0.5
    done
}

tail -n 0 -F "$LOG" "$TOMORROW" 2>/dev/null | awk -v out="$OUT" \
    -v s_co2="$(latest table_co2e_data)" \
    -v s_noise="$(latest table_noise_data)" \
    -v s_tvoc="$(latest table_tvoc_data)" \
    -v s_temp="$(latest table_temp_data)" \
    -v s_humi="$(latest table_humi_data)" \
    -v s_pm25="$(latest table_pm25_data)" \
    -v s_pm10="$(latest table_pm10_data)" \
    -v s_weather="$(grep '\"weather\":' "$LOG" 2>/dev/null | tail -n 1)" '
function emit(   tmp, sep) {
    tmp = out ".tmp"
    printf "{" > tmp
    sep = ""
    if ("co2" in v)   { printf "%s\"co2\":%s", sep, v["co2"] > tmp; sep = "," }
    if ("noise" in v) { printf "%s\"noise\":%s", sep, v["noise"] > tmp; sep = "," }
    if ("tvoc" in v)  { printf "%s\"tvoc\":%s", sep, v["tvoc"] > tmp; sep = "," }
    if ("Temp" in v)  { printf "%s\"temperature\":%s", sep, v["Temp"] > tmp; sep = "," }
    if ("Humi" in v)  { printf "%s\"humidity\":%s", sep, v["Humi"] > tmp; sep = "," }
    if ("PM25" in v)  { printf "%s\"pm25\":%s", sep, v["PM25"] > tmp; sep = "," }
    if ("PM10" in v)  { printf "%s\"pm10\":%s", sep, v["PM10"] > tmp; sep = "," }
    if ("weatherTemp" in v) { printf "%s\"weatherTemp\":%s", sep, v["weatherTemp"] > tmp; sep = "," }
    if ("aqi" in v)   { printf "%s\"aqi\":%s", sep, v["aqi"] > tmp; sep = "," }
    if ("tempMin" in v) { printf "%s\"tempMin\":%s", sep, v["tempMin"] > tmp; sep = "," }
    if ("tempMax" in v) { printf "%s\"tempMax\":%s", sep, v["tempMax"] > tmp; sep = "," }
    if ("uv" in v)    { printf "%s\"uv\":%s", sep, v["uv"] > tmp; sep = "," }
    if ("skycon" in v) { printf "%s\"skycon\":\"%s\"", sep, v["skycon"] > tmp; sep = "," }
    if ("cityName" in v) { printf "%s\"cityName\":\"%s\"", sep, v["cityName"] > tmp; sep = "," }
    printf "}\n" > tmp
    close(tmp)
    system("mv " tmp " " out)
}
function weather(line,   t, f, l) {
    f = "/userdata/etc/setting.ini"
    while ((getline l < f) > 0) {
        if (l ~ /^city_name_us=/) { v["cityName"] = substr(l, 14) }
    }
    close(f)
    if (match(line, /"temperature":[-0-9.]+/)) {
        t = substr(line, RSTART + 14, RLENGTH - 14)
        v["weatherTemp"] = t
    }
    if (match(line, /"aqi_us":[0-9]+/)) {
        t = substr(line, RSTART + 9, RLENGTH - 9)
        v["aqi"] = t
    }
    if (match(line, /"temp_min":[-0-9.]+/)) v["tempMin"] = substr(line, RSTART + 11, RLENGTH - 11)
    if (match(line, /"temp_max":[-0-9.]+/)) v["tempMax"] = substr(line, RSTART + 11, RLENGTH - 11)
    if (match(line, /"ultraviolet":[0-9.]+/)) v["uv"] = substr(line, RSTART + 14, RLENGTH - 14)
    if (match(line, /"skycon":"[A-Z_]+"/)) v["skycon"] = substr(line, RSTART + 10, RLENGTH - 11)
}
BEGIN {
    if (s_co2 != "") v["co2"] = s_co2
    if (s_noise != "") v["noise"] = s_noise
    if (s_tvoc != "") v["tvoc"] = (s_tvoc < 10 ? s_tvoc * 1000 : s_tvoc)
    if (s_temp != "") v["Temp"] = s_temp
    if (s_humi != "") v["Humi"] = s_humi
    if (s_pm25 != "") v["PM25"] = s_pm25
    if (s_pm10 != "") v["PM10"] = s_pm10
    if (s_weather != "") weather(s_weather)
    emit()
}
/"weather":/ { weather($0); emit(); next }
/updateValu/ {
    if (!match($0, /# [A-Za-z0-9]+/)) next
    key = substr($0, RSTART + 2, RLENGTH - 2)
    rest = substr($0, RSTART + RLENGTH)
    n = split(rest, parts, /[^0-9.]+/)
    val = ""
    for (i = n; i >= 1; i--) {
        if (parts[i] != "") { val = parts[i]; break }
    }
    if (val == "" || val == 99999) next
    v[key] = val
    emit()
}
'
