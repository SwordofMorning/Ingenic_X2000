# Export POSIX TZ from /etc/TZ (written by rtc_test / initialized by S00devs)
# so glibc 2.28 login and SSH shells reflect RTC timezone updates.
if [ -r /etc/TZ ]; then
    _tz=$(head -n 1 /etc/TZ 2>/dev/null | tr -d '\r\n')
elif [ -r /tmp/TZ ]; then
    _tz=$(head -n 1 /tmp/TZ 2>/dev/null | tr -d '\r\n')
else
    _tz=""
fi
[ -n "$_tz" ] && export TZ="$_tz"
unset _tz
