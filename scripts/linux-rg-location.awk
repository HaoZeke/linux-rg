# Profile clock, NMEA 0183 sentences, and checksums.
# mode=offset  prints +HHMM, or nothing when the zone is not built in.
# mode=nmea    prints one fix. mode=check reads sentences on stdin.
# mode=crc     prints the checksum of body.
# The generator is deterministic for a seed. Jitter of 0 does not draw.

function bit_weight(i) {
  if (i == 0) return 1
  if (i == 1) return 2
  if (i == 2) return 4
  if (i == 3) return 8
  if (i == 4) return 16
  if (i == 5) return 32
  if (i == 6) return 64
  return 128
}

function xor8(a, b,    i, r, aa, bb) {
  r = 0
  for (i = 0; i < 8; i++) {
    aa = int(a) % 2
    bb = int(b) % 2
    if (aa < 0) aa = -aa
    if (bb < 0) bb = -bb
    if (aa != bb) r += bit_weight(i)
    a = int(a / 2)
    b = int(b / 2)
  }
  return r
}

function nmea_crc(body,    i, c, ch) {
  c = 0
  for (i = 1; i <= length(body); i++) {
    ch = substr(body, i, 1)
    c = xor8(c, ordv[ch])
  }
  return c
}

function upper_hex(s,    i, c, out, p) {
  out = ""
  for (i = 1; i <= length(s); i++) {
    c = substr(s, i, 1)
    p = index("abcdef", c)
    if (p > 0) c = sprintf("%c", 64 + p)
    out = out c
  }
  return out
}

function lcg(s,    n) {
  # 32-bit LCG. Every product stays inside the exact integer range of awk.
  n = (1664525 * s) + 1013904223
  n = n - int(n / 4294967296) * 4294967296
  if (n < 0) n += 4294967296
  return n
}

# Reduce a decimal string modulo 2^32 without leaving the exact integers.
function mod32(text,    i, c, n) {
  n = 0
  for (i = 1; i <= length(text); i++) {
    c = substr(text, i, 1)
    if (c < "0" || c > "9") continue
    n = n * 10 + (c - "0")
    n = n - int(n / 4294967296) * 4294967296
  }
  return n
}

# Uniform on [-1, 1]. Two of them averaged sit nearer zero, which is the
# shape of a stationary receiver. No libm: some awk builds have no sqrt or cos.
function unit() {
  seed = lcg(seed)
  return (seed / 4294967296) * 2 - 1
}

function cos_deg(deg,    x, x2, x4, c) {
  x = deg * 0.017453292519943295
  x2 = x * x
  x4 = x2 * x2
  c = 1 - x2 / 2 + x4 / 24 - x4 * x2 / 720 + x4 * x4 / 40320
  if (c < 0) c = -c
  if (c < 0.01) c = 0.01
  return c
}

function days_from_civil(y, m, d,    era, yoe, doy, doe) {
  y += 0
  m += 0
  d += 0
  if (m <= 2) {
    y--
    m += 9
  } else {
    m -= 3
  }
  era = int(y / 400)
  yoe = y - era * 400
  doy = int((153 * m + 2) / 5) + d - 1
  doe = yoe * 365 + int(yoe / 4) - int(yoe / 100) + doy
  return era * 146097 + doe - 719468
}

function civil_from_days(days,    z, era, doe, yoe, y, doy, mp, d, m) {
  z = days + 719468
  era = int(z / 146097)
  doe = z - era * 146097
  yoe = int((doe - int(doe / 1460) + int(doe / 36524) - int(doe / 146096)) / 365)
  y = yoe + era * 400
  doy = doe - (365 * yoe + int(yoe / 4) - int(yoe / 100))
  mp = int((5 * doy + 2) / 153)
  d = doy - int((153 * mp + 2) / 5) + 1
  m = mp < 10 ? mp + 3 : mp - 9
  if (m <= 2) y++
  Y = y
  M = m
  D = d
}

function weekday_sun0(y, m, d,    days, w) {
  days = days_from_civil(y, m, d)
  w = (days + 4) % 7
  if (w < 0) w += 7
  return w
}

function month_days(y, m) {
  if (m == 1 || m == 3 || m == 5 || m == 7 || m == 8 || m == 10 || m == 12) return 31
  if (m == 4 || m == 6 || m == 9 || m == 11) return 30
  if ((y % 4 == 0 && y % 100 != 0) || (y % 400 == 0)) return 29
  return 28
}

function last_sunday(y, m,    dim, w) {
  dim = month_days(y, m)
  w = weekday_sun0(y, m, dim)
  return dim - w
}

# Europe/Berlin uses the EU rule of 1996: the last Sunday in March at 01:00 UTC
# through the last Sunday in October at 01:00 UTC.
function offset_of(zone, epoch,    days, y, start, end) {
  if (zone == "UTC" || zone == "Etc/UTC" || zone == "Etc/GMT" || zone == "Atlantic/Reykjavik")
    return "+0000"
  if (zone == "Asia/Tokyo")
    return "+0900"
  if (zone == "Europe/Berlin") {
    days = int(epoch / 86400)
    if ((epoch % 86400) < 0) days--
    civil_from_days(days)
    y = Y
    if (y < 1996 || y > 2099) return ""
    start = days_from_civil(y, 3, last_sunday(y, 3)) * 86400 + 3600
    end = days_from_civil(y, 10, last_sunday(y, 10)) * 86400 + 3600
    if (epoch >= start && epoch < end) return "+0200"
    return "+0100"
  }
  return ""
}

function fmt_hms(epoch,    sod, hh, mm, ss) {
  sod = epoch % 86400
  if (sod < 0) sod += 86400
  hh = int(sod / 3600)
  mm = int((sod % 3600) / 60)
  ss = sod % 60
  return sprintf("%02d%02d%02d.00", hh, mm, ss)
}

function fmt_date(epoch,    days) {
  days = int(epoch / 86400)
  if ((epoch % 86400) < 0) days--
  civil_from_days(days)
  return sprintf("%02d%02d%02d", D, M, Y % 100)
}

function fmt_dm(dec, islon,    sign, a, e4, deg, min_e4, whole, frac) {
  if (dec < 0) {
    sign = -1
    a = -dec
  } else {
    sign = 1
    a = dec
  }
  e4 = int(a * 600000 + 0.5)
  deg = int(e4 / 600000)
  min_e4 = e4 - deg * 600000
  if (min_e4 >= 600000) {
    deg++
    min_e4 -= 600000
  }
  whole = int(min_e4 / 10000)
  frac = min_e4 - whole * 10000
  if (islon) return sprintf("%03d%02d.%04d", deg, whole, frac)
  return sprintf("%02d%02d.%04d", deg, whole, frac)
}

function hemi_ns(dec) { return dec < 0 ? "S" : "N" }
function hemi_ew(dec) { return dec < 0 ? "W" : "E" }

function nmea_deg(dm, hemi,    v, deg, minutes, dec) {
  v = dm + 0
  deg = int(v / 100)
  minutes = v - deg * 100
  dec = deg + minutes / 60
  if (hemi == "S" || hemi == "W") dec = -dec
  return dec
}

function emit(body) {
  printf "$%s*%02X\r\n", body, nmea_crc(body)
  fflush()
}

function snr_of(base,    d, s) {
  if ((jitter + 0) == 0) return base
  seed = lcg(seed)
  d = int(seed % 5) - 2
  s = base + d
  if (s < 20) s = 20
  if (s > 50) s = 50
  return s
}

function emit_gsv(    m, s, i, body) {
  for (m = 1; m <= 2; m++) {
    body = sprintf("GPGSV,2,%d,08", m)
    for (s = 1; s <= 4; s++) {
      i = (m - 1) * 4 + s
      body = sprintf("%s,%02d,%02d,%03d,%02d", body, i, sat_el[i], sat_az[i], snr_of(sat_snr[i]))
    }
    emit(body)
  }
}

function emit_fix(    i, nprev, lat2, lon2, alt2, t, d, body, dm_lat, dm_lon) {
  seed = mod32(seed "")
  # One fix draws 14 values when it jitters: six for the position and one
  # for each of eight satellites. Earlier fixes consume their own draws, so
  # two fixes do not share a window shifted by one step.
  nprev = fixn + 0
  if ((jitter + 0) > 0) {
    for (i = 0; i < nprev * 14; i++) seed = lcg(seed)
  }
  lat2 = lat + 0
  lon2 = lon + 0
  alt2 = alt + 0
  if ((jitter + 0) > 0) {
    lat2 += (unit() + unit()) * 0.5 * jitter / 111320
    lon2 += (unit() + unit()) * 0.5 * jitter / (111320 * cos_deg(lat2))
    alt2 += (unit() + unit()) * 0.5 * jitter * 1.5
  }
  if (lat2 > 90) lat2 = 90
  if (lat2 < -90) lat2 = -90
  while (lon2 > 180) lon2 -= 360
  while (lon2 < -180) lon2 += 360
  t = fmt_hms(epoch + 0)
  d = fmt_date(epoch + 0)
  dm_lat = fmt_dm(lat2, 0)
  dm_lon = fmt_dm(lon2, 1)
  body = sprintf("GPGGA,%s,%s,%s,%s,%s,1,08,1.0,%.1f,M,0.0,M,,", t, dm_lat, hemi_ns(lat2), dm_lon, hemi_ew(lon2), alt2)
  emit(body)
  body = sprintf("GPRMC,%s,A,%s,%s,%s,%s,0.0,0.0,%s,,,A", t, dm_lat, hemi_ns(lat2), dm_lon, hemi_ew(lon2), d)
  emit(body)
  emit("GPGSA,A,3,01,02,03,04,05,06,07,08,,,,,1.2,1.0,0.7")
  emit_gsv()
}

function fail(msg) {
  printf "FAIL: %s\n", msg > "/dev/stderr"
  bad = 1
  exit 1
}

function near(a, b,    d) {
  d = a - b
  if (d < 0) d = -d
  return d <= 0.00002
}

function kind_of(t) {
  return substr(t, length(t) - 2, 3)
}

function printable(text,    i, ch) {
  for (i = 1; i <= length(text); i++) {
    ch = substr(text, i, 1)
    if (!(ch in ordv)) return 0
  }
  return 1
}

function dm_ok(dm, limit,    v, deg, minutes) {
  if (dm !~ /^[0-9]+(\.[0-9]+)?$/) return 0
  v = dm + 0
  deg = int(v / 100)
  minutes = v - deg * 100
  if (minutes < 0 || minutes >= 60) return 0
  if (deg > limit) return 0
  if (deg == limit && minutes > 0) return 0
  return 1
}

function clock_ok(t,    h, m, s) {
  if (t !~ /^[0-9][0-9][0-9][0-9][0-9][0-9](\.[0-9]+)?$/) return 0
  h = substr(t, 1, 2) + 0
  m = substr(t, 3, 2) + 0
  s = substr(t, 5, 2) + 0
  if (h > 23 || m > 59 || s > 60) return 0
  return 1
}

function hemi_ns_ok(h) { return h == "N" || h == "S" }
function hemi_ew_ok(h) { return h == "E" || h == "W" }

BEGIN {
  if (ENVIRON["LOCATION_MODE"] != "") mode = ENVIRON["LOCATION_MODE"]
  if (ENVIRON["LOCATION_LAT"] != "") lat = ENVIRON["LOCATION_LAT"]
  if (ENVIRON["LOCATION_LON"] != "") lon = ENVIRON["LOCATION_LON"]
  if (ENVIRON["LOCATION_ALT"] != "") alt = ENVIRON["LOCATION_ALT"]
  if (ENVIRON["LOCATION_EPOCH"] != "") epoch = ENVIRON["LOCATION_EPOCH"]
  if (ENVIRON["LOCATION_FIXN"] != "") fixn = ENVIRON["LOCATION_FIXN"]
  if (ENVIRON["LOCATION_JITTER"] != "") jitter = ENVIRON["LOCATION_JITTER"]
  if (ENVIRON["LOCATION_SEED"] != "") seed = ENVIRON["LOCATION_SEED"]
  if (ENVIRON["LOCATION_ZONE"] != "") zone = ENVIRON["LOCATION_ZONE"]
  if (ENVIRON["LOCATION_BODY"] != "") body = ENVIRON["LOCATION_BODY"]
  for (i = 32; i <= 126; i++) ordv[sprintf("%c", i)] = i
  sat_el[1] = 45; sat_az[1] = 90; sat_snr[1] = 40
  sat_el[2] = 30; sat_az[2] = 180; sat_snr[2] = 38
  sat_el[3] = 60; sat_az[3] = 270; sat_snr[3] = 42
  sat_el[4] = 15; sat_az[4] = 0; sat_snr[4] = 35
  sat_el[5] = 50; sat_az[5] = 45; sat_snr[5] = 41
  sat_el[6] = 20; sat_az[6] = 135; sat_snr[6] = 36
  sat_el[7] = 55; sat_az[7] = 225; sat_snr[7] = 39
  sat_el[8] = 10; sat_az[8] = 315; sat_snr[8] = 33
  if (mode == "offset") {
    off = offset_of(zone, epoch + 0)
    if (off != "") print off
    exit 0
  }
  if (mode == "crc") {
    printf "%02X\n", nmea_crc(body)
    exit 0
  }
  if (mode == "nmea") {
    emit_fix()
    exit 0
  }
  if (mode != "check") exit 2
  fixes = 0
  sentences = 0
  have_gga = 0
  bad = 0
}

mode == "check" {
  sub(/\r$/, "")
  if ($0 == "" || substr($0, 1, 1) == "#") next
  if (substr($0, 1, 1) != "$") fail("not an NMEA sentence")
  star = index($0, "*")
  if (star < 4) fail("checksum is missing")
  body = substr($0, 2, star - 2)
  got = substr($0, star + 1)
  if (!printable(body)) fail("sentence has a non-printable byte")
  if (length(got) != 2 || upper_hex(got) !~ /^[0-9A-F][0-9A-F]$/) fail("checksum field")
  expect = sprintf("%02X", nmea_crc(body))
  if (upper_hex(got) != expect) fail("checksum")
  sentences++
  n = split(body, f, ",")
  k = kind_of(f[1])
  if (k == "GGA") {
    if (n < 10) fail("GGA is short")
    if (!clock_ok(f[2])) fail("utc")
    if (!hemi_ns_ok(f[4]) || !hemi_ew_ok(f[6])) fail("hemisphere")
    if (!dm_ok(f[3], 90) || !dm_ok(f[5], 180)) fail("coordinates")
    glat = nmea_deg(f[3], f[4])
    glon = nmea_deg(f[5], f[6])
    galt = f[10] + 0
    gtime = f[2]
    have_gga = 1
    fixes++
  } else if (k == "RMC") {
    if (!have_gga) fail("RMC before GGA")
    if (n < 10) fail("RMC is short")
    if (!clock_ok(f[2])) fail("utc")
    if (!hemi_ns_ok(f[5]) || !hemi_ew_ok(f[7])) fail("hemisphere")
    if (!dm_ok(f[4], 90) || !dm_ok(f[6], 180)) fail("coordinates")
    rlat = nmea_deg(f[4], f[5])
    rlon = nmea_deg(f[6], f[7])
    if (!near(glat, rlat) || !near(glon, rlon)) fail("positions differ")
    if (f[2] != gtime) fail("timestamps differ")
    gdate = f[10]
    have_gga = 0
  }
}

END {
  if (mode != "check") exit
  if (bad) exit 1
  if (fixes < 1) fail("no fix")
  printf "ok checksum\n"
  printf "sentences=%d\n", sentences
  printf "fixes=%d\n", fixes
  printf "latitude=%.6f\n", glat
  printf "longitude=%.6f\n", glon
  printf "altitude_m=%.1f\n", galt
  printf "utc=%s\n", gtime
  printf "date=%s\n", gdate
}
