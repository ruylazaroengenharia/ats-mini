#ifndef PAGE_ONLINE_H
#define PAGE_ONLINE_H

#include <Arduino.h>

static const char pageOnlineTitle[] PROGMEM = "ATS-Mini Online";

static const char pageOnline[] PROGMEM = R"HTML(<H1>{{title}}</H1>
{{{navigation}}}
<FORM ACTION="/online" METHOD="POST">
  <TABLE COLUMNS="2">
    <TR><TH COLSPAN="2" CLASS="HEADING">Station</TH></TR>
    <TR><TD CLASS="LABEL">Callsign</TD><TD><INPUT TYPE="TEXT" NAME="callsign" VALUE="{{callsign}}" MAXLENGTH="12" PATTERN="[A-Za-z0-9/\-]{3,12}" PLACEHOLDER="PY2XXX"><BR><SMALL>Used to log in to the DX Cluster and APRS-IS (read-only, no passcode needed)</SMALL></TD></TR>
    <TR><TD CLASS="LABEL">Latitude</TD><TD><INPUT TYPE="TEXT" NAME="lat" VALUE="{{lat}}" PLACEHOLDER="-23.5505"><BR><SMALL>Decimal degrees, negative for South</SMALL></TD></TR>
    <TR><TD CLASS="LABEL">Longitude</TD><TD><INPUT TYPE="TEXT" NAME="lon" VALUE="{{lon}}" PLACEHOLDER="-46.6333"><BR><SMALL>Decimal degrees, negative for West.</SMALL></TD></TR>
    <TR><TH COLSPAN="2" CLASS="HEADING">DX Cluster</TH></TR>
    <TR><TD CLASS="LABEL">Host</TD><TD><INPUT TYPE="TEXT" NAME="dxhost" VALUE="{{dxhost}}" PLACEHOLDER="{{dxhost_default}}"></TD></TR>
    <TR><TD CLASS="LABEL">Port</TD><TD><INPUT TYPE="NUMBER" NAME="dxport" MIN="1" MAX="65535" VALUE="{{dxport}}" REQUIRED></TD></TR>
    <TR><TD CLASS="LABEL">Stay Connected</TD><TD><INPUT TYPE="CHECKBOX" NAME="dxbg" VALUE="on" {{dxbg}}><BR><SMALL>Keep collecting spots while the DX Cluster screen is closed. Wi-Fi traffic can add noise on AM/SW.</SMALL></TD></TR>
    <TR><TH COLSPAN="2" CLASS="HEADING">APRS-IS</TH></TR>
    <TR><TD CLASS="LABEL">Server</TD><TD><INPUT TYPE="TEXT" NAME="aprshost" VALUE="{{aprshost}}" PLACEHOLDER="{{aprshost_default}}"></TD></TR>
    <TR><TD CLASS="LABEL">Port</TD><TD><INPUT TYPE="NUMBER" NAME="aprsport" MIN="1" MAX="65535" VALUE="{{aprsport}}" REQUIRED></TD></TR>
    <TR><TD CLASS="LABEL">Range</TD><TD><INPUT TYPE="NUMBER" NAME="aprsrange" MIN="1" MAX="1000" VALUE="{{aprsrange}}" REQUIRED><BR><SMALL>Kilometers around your location</SMALL></TD></TR>
    <TR><TD CLASS="LABEL">Stay Connected</TD><TD><INPUT TYPE="CHECKBOX" NAME="aprsbg" VALUE="on" {{aprsbg}}><BR><SMALL>Keep collecting stations while the APRS screen is closed</SMALL></TD></TR>
    <TR><TH COLSPAN="2" CLASS="HEADING">Satellites</TH></TR>
    <TR><TD CLASS="LABEL">NORAD IDs</TD><TD><INPUT TYPE="TEXT" NAME="satids" VALUE="{{satids}}" PLACEHOLDER="{{satids_default}}"><BR><SMALL>Up to 10 catalog numbers separated by commas (25544 = ISS, 27607 = SO-50). Orbital elements come from CelesTrak once a day.</SMALL></TD></TR>
    <TR><TD CLASS="LABEL">Alert</TD><TD><INPUT TYPE="NUMBER" NAME="satalert" MIN="0" MAX="60" VALUE="{{satalert}}" REQUIRED> minutes before a pass<BR><SMALL>0 turns alerts off. Alerts need the radio on Wi-Fi and the clock set.</SMALL></TD></TR>
    <TR><TD CLASS="LABEL">Minimum Elevation</TD><TD><INPUT TYPE="NUMBER" NAME="satminel" MIN="0" MAX="60" VALUE="{{satminel}}" REQUIRED> degrees</TD></TR>
    <TR><TH COLSPAN="2" CLASS="HEADING">Weather</TH></TR>
    <TR><TD CLASS="LABEL">Source</TD><TD>Open-Meteo forecast for the location above (no API key needed)</TD></TR>
    <TR><TH COLSPAN="2" CLASS="HEADING"><INPUT TYPE="SUBMIT" VALUE="Save"></TH></TR>
  </TABLE>
</FORM>
)HTML";

#endif // PAGE_ONLINE_H
