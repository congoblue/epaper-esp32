/**
 * ----------------------------------------------------------------------------
 * E paper BBC headlines
 * ----------------------------------------------------------------------------
 */

#include <Arduino.h>
#include <esp_sleep.h>
#include <esp_timer.h>
#include <SPI.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <ArduinoJson.h>
#include "EPD_3in52.h"
#include "epdpaint.h"
#include "u8g2_epd.h"
#include "credentials.h"

#include "global.h"
#include "main.h"


#define NEWS_URL        "https://feeds.bbci.co.uk/news/rss.xml"
#define GEO_URL         "http://ip-api.com/json/?fields=status,city,lat,lon"
#define WEATHER_URL     "https://api.open-meteo.com/v1/forecast?latitude=%.4f&longitude=%.4f" \
                        "&current=temperature_2m,wind_speed_10m,pressure_msl" \
                        "&hourly=temperature_2m,precipitation_probability,weather_code&forecast_hours=24&wind_speed_unit=mph&timezone=auto"
#define NUM_HEADLINES   3
#define TITLE_LEN       160
#define WIFI_TIMEOUT_MS 20000
#define REFRESH_US      (15ULL*60*1000000)  //15 mins
//#define REFRESH_US      (1ULL*60*1000000)  //30 mins
#define RETRY_US        (5ULL*60*1000000)   //5 mins after a failure

// screen layout (rotated, WIDTH x HEIGHT)
#define SPLIT_X         240                 //divider between headlines (left 2/3) and weather (right 1/3)
#define HEADER_H        25
#define WEATHER_CX      ((SPLIT_X+WIDTH)/2)
#define HEATING_Y       184                 //top of heating section, below headlines

#ifndef HEATING_URL
#define HEATING_URL     "http://192.168.1.240:8080/data"    //ebusd JSON
#endif

// LATITUDE, LONGITUDE and LOCATION_NAME can be defined in credentials.h,
// otherwise location is looked up from the public IP address

#ifndef TIMEZONE
#define TIMEZONE        "GMT0BST,M3.5.0/1,M10.5.0"  //UK, POSIX TZ format
#endif
#define NTP_SERVER      "pool.ntp.org"

// ----------------------------------------------------------------------------
// Global vars
// ----------------------------------------------------------------------------

Epd epd;

char headlines[NUM_HEADLINES][TITLE_LEN];
char fetchtime[16];     //empty if time sync failed
#ifdef LILIGO
int battpct;            //battery charge 0-100
bool battusb;           //true if on USB power (voltage above a full battery)
#endif

struct {
    bool ok;
    float temp;         //C
    float wind;         //mph
    float pressure;     //hPa, sea level
    float tmin, tmax;   //C, next 24 hours
    int rain;           //% chance in next hour
    const char *raintype;
    char place[32];
} weather;

struct {
    bool ok;
    float room;         //C, NAN if missing
    float hw;           //C
    float press;        //bar
    char state[16];
} heating;


// ----------------------------------------------------------------------------
// WiFi
// ----------------------------------------------------------------------------

bool ConnectWiFi(void)
{
    uint32_t start=millis();

    WiFi.mode(WIFI_STA);
    WiFi.setSleep(false); //modem sleep stalls large downloads, we're only awake briefly anyway
    WiFi.begin(SSID, PWD);
    DBG("Connecting to WiFi");
    while (WiFi.status()!=WL_CONNECTED)
    {
        if (millis()-start>WIFI_TIMEOUT_MS)
        {
            DBG(" timeout\r\n");
            return false;
        }
        DBG(".");
        delay(250);
    }
    DBG(" connected, IP %s\r\n", WiFi.localIP().toString().c_str());
    return true;
}

// ----------------------------------------------------------------------------
// Local time from NTP, eg "Sat 12:45"
// ----------------------------------------------------------------------------

void GetFetchTime(void)
{
    struct tm t;

    fetchtime[0]=0;
    if (getLocalTime(&t, 5000)) strftime(fetchtime, sizeof(fetchtime), "%a %H:%M", &t);
    else DBG("NTP time sync failed\r\n");
}

// ----------------------------------------------------------------------------
// Convert an RSS title to plain ASCII the fonts can draw (chars 32-126 only)
// ----------------------------------------------------------------------------

void CleanTitle(String t, char *out, int len)
{
    unsigned int i;
    int n=0;
    unsigned char ch;

    t.replace("<![CDATA[", "");
    t.replace("]]>", "");
    t.replace("&quot;", "\"");
    t.replace("&apos;", "'");
    t.replace("&#39;", "'");
    t.replace("&lt;", "<");
    t.replace("&gt;", ">");
    t.replace("&amp;", "&"); //last so we don't double decode
    t.trim();

    for (i=0; i<t.length() && n<len-4; i++)
    {
        ch=t[i];
        if (ch>=32 && ch<127) out[n++]=ch;
        else if (ch==0xE2 && i+2<t.length() && (unsigned char)t[i+1]==0x80) //UTF-8 punctuation
        {
            ch=t[i+2];
            if (ch==0x98 || ch==0x99) out[n++]='\'';
            else if (ch==0x9C || ch==0x9D) out[n++]='"';
            else if (ch==0x93 || ch==0x94) out[n++]='-';
            else if (ch==0xA6) {out[n++]='.'; out[n++]='.'; out[n++]='.';}
            i+=2;
        }
        else if (ch==0xC2 && i+1<t.length() && (unsigned char)t[i+1]==0xA3) //pound sign
        {
            out[n++]='G'; out[n++]='B'; out[n++]='P';
            i+=1;
        }
        else if (ch>=0xC0) i+=(ch>=0xF0)?3:(ch>=0xE0)?2:1; //skip any other multibyte char
    }
    out[n]=0;
}

// ----------------------------------------------------------------------------
// Fetch the BBC news RSS feed and pull out the first item titles
// returns number of headlines found
// ----------------------------------------------------------------------------

int FetchHeadlines(void)
{
    WiFiClientSecure client;
    HTTPClient http;
    int count=0, code;
    char ch;
    String t;

    client.setInsecure(); //no cert check, we only read public headlines
    http.useHTTP10(true); //avoid chunked encoding so the stream is plain XML
    http.setTimeout(10000);
    http.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);
    if (!http.begin(client, NEWS_URL)) return 0;

    code=http.GET();
    if (code!=HTTP_CODE_OK)
    {
        DBG("HTTP GET failed: %d\r\n", code);
        http.end();
        return 0;
    }

    Stream &s=http.getStream();
    t.reserve(TITLE_LEN*2);
    while (count<NUM_HEADLINES)
    {
        //skip the channel title, only want <item> titles
        if (!s.find("<item>") || !s.find("<title>")) break;
        t="";
        while (s.readBytes(&ch, 1)==1)
        {
            t+=ch;
            if (t.endsWith("</title>") || t.length()>1000) break;
        }
        if (!t.endsWith("</title>")) break;
        t.remove(t.length()-8);
        CleanTitle(t, headlines[count], TITLE_LEN);
        DBG("%d: %s\r\n", count+1, headlines[count]);
        count++;
    }
    http.end();
    return count;
}

// ----------------------------------------------------------------------------
// GET a url and parse the JSON response
// ----------------------------------------------------------------------------

bool GetJson(const char *url, JsonDocument &doc, JsonDocument *filter=NULL)
{
    DeserializationError err;
    WiFiClientSecure sclient;
    WiFiClient client;
    HTTPClient http;
    bool secure=(strncmp(url, "https", 5)==0);
    int code;

    sclient.setInsecure(); //no cert check, public read only data
    http.useHTTP10(true);
    http.setTimeout(10000);
    if (!http.begin(secure ? (WiFiClient &)sclient : client, url)) return false;

    code=http.GET();
    if (code!=HTTP_CODE_OK)
    {
        DBG("HTTP GET %s failed: %d\r\n", url, code);
        http.end();
        return false;
    }
    //read the whole body first, parsing straight from the stream gave IncompleteInput on large responses
    String body=http.getString();
    int expected=http.getSize();
    http.end();
    if (filter) err=deserializeJson(doc, body, DeserializationOption::Filter(*filter));
    else err=deserializeJson(doc, body);
    if (err) DBG("JSON error: %s (got %u of %d bytes)\r\n", err.c_str(), body.length(), expected);
    return !err;
}

// ----------------------------------------------------------------------------
// Fetch boiler readings from ebusd
// ----------------------------------------------------------------------------

bool FetchHeating(void)
{
    JsonDocument doc, filter;

    heating.ok=false;
    //response is ~36k, only keep the fields we show
    filter["350"]["messages"]["DisplayedRoomTemp"]["fields"]["temp"]["value"]=true;
    filter["v65"]["messages"]["State"]["fields"]["temp"]["value"]=true;
    filter["v65"]["messages"]["State"]["fields"]["state"]["value"]=true;
    filter["bai"]["messages"]["WaterPressure"]["fields"]["press"]["value"]=true;
    if (!GetJson(HEATING_URL, doc, &filter)) return false;

    JsonObject state=doc["v65"]["messages"]["State"]["fields"];
    heating.room=doc["350"]["messages"]["DisplayedRoomTemp"]["fields"]["temp"]["value"] | NAN;
    heating.hw=state["temp"]["value"] | NAN;
    heating.press=doc["bai"]["messages"]["WaterPressure"]["fields"]["press"]["value"] | NAN;
    strlcpy(heating.state, state["state"]["value"] | "--", sizeof(heating.state));
    heating.state[0]=toupper(heating.state[0]);
    heating.ok=true;
    DBG("Heating: room %.1fC, HW %.1fC, %s, %.2fbar\r\n", heating.room, heating.hw, heating.state, heating.press);
    return true;
}

// ----------------------------------------------------------------------------
// Describe precipitation from a WMO weather code
// ----------------------------------------------------------------------------

const char *RainType(int code)
{
    switch (code)
    {
        case 51: return "Light drizzle";
        case 53: return "Drizzle";
        case 55: return "Heavy drizzle";
        case 56: case 57: return "Freezing drizzle";
        case 61: return "Light rain";
        case 63: return "Rain";
        case 65: return "Heavy rain";
        case 66: case 67: return "Freezing rain";
        case 71: return "Light snow";
        case 73: return "Snow";
        case 75: return "Heavy snow";
        case 77: return "Snow grains";
        case 80: return "Light showers";
        case 81: return "Showers";
        case 82: return "Heavy showers";
        case 85: return "Snow showers";
        case 86: return "Heavy snow shwrs";
        case 95: return "Thunderstorm";
        case 96: case 99: return "Thunder + hail";
        default: return "No rain";  //0-48 are clear, cloud and fog
    }
}

// ----------------------------------------------------------------------------
// Fetch current weather from open-meteo.com
// ----------------------------------------------------------------------------

bool FetchWeather(void)
{
    JsonDocument doc;
    float lat, lon;
    char url[300];

    weather.ok=false;
#if defined(LATITUDE) && defined(LONGITUDE)
    lat=LATITUDE;
    lon=LONGITUDE;
  #ifdef LOCATION_NAME
    strlcpy(weather.place, LOCATION_NAME, sizeof(weather.place));
  #else
    strlcpy(weather.place, "Weather", sizeof(weather.place));
  #endif
#else
    if (!GetJson(GEO_URL, doc) || strcmp(doc["status"] | "", "success")!=0) return false;
    lat=doc["lat"];
    lon=doc["lon"];
    strlcpy(weather.place, doc["city"] | "Weather", sizeof(weather.place));
    doc.clear();
#endif

    snprintf(url, sizeof(url), WEATHER_URL, lat, lon);
    if (!GetJson(url, doc)) return false;

    JsonObject cur=doc["current"];
    JsonArray rain=doc["hourly"]["precipitation_probability"];
    JsonArray code=doc["hourly"]["weather_code"];
    JsonArray temps=doc["hourly"]["temperature_2m"];
    if (cur.isNull() || rain.isNull() || code.isNull() || temps.size()==0) return false;
    weather.tmin=weather.tmax=temps[0];
    for (float t : temps)
    {
        weather.tmin=min(weather.tmin, t);
        weather.tmax=max(weather.tmax, t);
    }
    weather.temp=cur["temperature_2m"];
    weather.wind=cur["wind_speed_10m"];
    weather.pressure=cur["pressure_msl"];
    weather.rain=max(rain[0] | 0, rain[1] | 0); //next 60 mins spans this hour and the next
    weather.raintype=RainType(max(code[0] | 0, code[1] | 0)); //higher code is the worse weather
    weather.ok=true;
    DBG("%s: %.1fC (%.0f-%.0f), %.0fmph, %.0fhPa, %s", weather.place, weather.temp, weather.tmin, weather.tmax, weather.wind, weather.pressure, weather.raintype);
    if (strcmp(weather.raintype, "No rain")!=0) DBG(" %d%%", weather.rain);
    DBG("\r\n");
    return true;
}

// ----------------------------------------------------------------------------
// Draw to the frame buffer and update the display
// ----------------------------------------------------------------------------

void ShowScreen(void)
{
    //lut_GC alternates waveforms each call, so it must be a white clear followed by the image
    epd.display_NUM(EPD_3IN52_WHITE);
    epd.lut_GC();
    epd.refresh();

    epd.SendCommand(0x50);
    epd.SendData(0x17);

    epd.display_part(GetImage(), 0, 0, HEIGHT, WIDTH); //width,height if not rotated
    epd.lut_GC();
    epd.refresh();
}

// ----------------------------------------------------------------------------
// Screen layout, drawn with U8g2 then copied into the e-paper frame buffer
// ----------------------------------------------------------------------------

#define FONT_BODY       u8g2_font_bytesize_tf
#define FONT_LABEL      u8g2_font_sonicmania_tr        //small labels above or beside values
#define FONT_BIG        u8g2_font_logisoso32_tf     //current temperature
#define DEG             "\xC2\xB0"                  //UTF-8 degree sign, in the _tf fonts

enum {TEXT_LEFT, TEXT_CENTRE, TEXT_RIGHT};

U8G2_EPD gfx;

//one line of text with its left edge, centre or right edge at x and its top at y
void Text(const char *s, const uint8_t *font, int x, int y, int anchor=TEXT_LEFT)
{
    gfx.setFont(font);
    if (anchor==TEXT_CENTRE) x-=gfx.getUTF8Width(s)/2;
    else if (anchor==TEXT_RIGHT) x-=gfx.getUTF8Width(s);
    gfx.drawUTF8(x, y, s);
}

//distance between lines of text in font
int LineHeight(const uint8_t *font)
{
    gfx.setFont(font);
    return gfx.getAscent()-gfx.getDescent()+2;
}

//word wrap ASCII text s into width w, at most maxlines lines from top y,
//ending with ... if it doesn't all fit; returns the number of lines drawn
int WrapText(const char *s, const uint8_t *font, int x, int y, int w, int maxlines)
{
    char line[TITLE_LEN+4];
    int n=0, fit, end, lineh=LineHeight(font);

    gfx.setFont(font);
    while (*s==' ') s++;
    while (*s && n<maxlines)
    {
        //longest run of whole words that fits
        fit=0;
        end=0;
        while (s[end])
        {
            while (s[end] && s[end]!=' ') end++;
            memcpy(line, s, end);
            line[end]=0;
            if (gfx.getUTF8Width(line)>w) break;
            fit=end;
            while (s[end]==' ') end++;
        }
        //a single word wider than the line is split
        if (fit==0)
        {
            for (fit=1; s[fit] && s[fit]!=' '; fit++)
            {
                memcpy(line, s, fit+1);
                line[fit+1]=0;
                if (gfx.getUTF8Width(line)>w) break;
            }
        }
        memcpy(line, s, fit);
        line[fit]=0;
        s+=fit;
        while (*s==' ') s++;

        //out of lines with text left over, so trim to make room for ...
        if (n==maxlines-1 && *s)
        {
            strcat(line, "...");
            while (fit>0 && gfx.getUTF8Width(line)>w)
            {
                line[--fit]=0;
                strcat(line, "...");
            }
        }
        gfx.drawUTF8(x, y+n*lineh, line);
        n++;
    }
    return n;
}

void FormatTemp(char *buf, int len, float t)
{
    snprintf(buf, len, "%.0f", t);
    if (strcmp(buf, "-0")==0) strlcpy(buf, "0", len);
}

#ifdef LILIGO
#define BATT_ADC_PIN    2       //T7-S3 battery voltage, through a 1:2 divider
#define BATT_EMPTY_MV   3300
#define BATT_FULL_MV    4200
#define BATT_USB_MV     4200    //above this assume USB power
#define BATT_W          20      //battery body, excluding the terminal nub
#define BATT_H          10

//read before WiFi starts, so the radio load doesn't pull the voltage down
void ReadBattery(void)
{
    uint32_t mv=0;
    int i;

    analogSetPinAttenuation(BATT_ADC_PIN, ADC_11db);
    for (i=0; i<16; i++) mv+=analogReadMilliVolts(BATT_ADC_PIN);
    mv=mv*2/16;
    battusb=(mv>BATT_USB_MV);
    battpct=constrain(((int)mv-BATT_EMPTY_MV)*100/(BATT_FULL_MV-BATT_EMPTY_MV), 0, 100);
    DBG("Battery %umV, %d%%\r\n", (unsigned int)mv, battpct);
}

//zigzag lightning bolt through the battery body at x,y, shifted dx to thicken it
void DrawBolt(int x, int y, int dx)
{
    gfx.drawLine(x+12+dx, y-3, x+7+dx, y+5);
    gfx.drawLine(x+7+dx, y+5, x+13+dx, y+4);
    gfx.drawLine(x+13+dx, y+4, x+8+dx, y+BATT_H+2);
}

//battery symbol ending at rx, centred on a line of body text at y: charge level fill,
//or a charging bolt on USB; returns the left edge
int DrawBattery(int rx, int y)
{
    int x, dx, fill;

    gfx.setFont(FONT_BODY);
    x=rx-BATT_W-2;      //body + nub
    y+=(gfx.getAscent()-BATT_H)/2;
    gfx.drawFrame(x, y, BATT_W, BATT_H);
    gfx.drawBox(x+BATT_W, y+3, 2, BATT_H-6);
    if (battusb)
    {
        gfx.setDrawColor(0);    //white margin cut into the outline
        for (dx=-2; dx<=3; dx++) DrawBolt(x, y, dx);
        gfx.setDrawColor(1);
        for (dx=0; dx<=1; dx++) DrawBolt(x, y, dx);
    }
    else
    {
        fill=(BATT_W-4)*battpct/100;
        if (fill>0) gfx.drawBox(x+2, y+2, fill, BATT_H-4);
    }
    return x;
}
#endif

void DrawHeadlines(int count)
{
    const int lineh=LineHeight(FONT_BODY);
    int i, y, lines;

    Text("BBC News", FONT_BODY, 0, 5);
#ifdef LILIGO
    Text(fetchtime, FONT_BODY, DrawBattery(SPLIT_X-4, 5)-8, 5, TEXT_RIGHT);
#else
    Text(fetchtime, FONT_BODY, SPLIT_X-4, 5, TEXT_RIGHT);
#endif

    if (count==0)
    {
        Text("Unavailable", FONT_BODY, SPLIT_X/2, (HEADER_H+HEATING_Y-lineh)/2, TEXT_CENTRE);
        return;
    }

    //word wrap within the left panel, cut off with ... if it would run into the heating section
    y=HEADER_H+5;
    for (i=0; i<count && y+lineh<=HEATING_Y-4; i++)
    {
        lines=WrapText(headlines[i], FONT_BODY, 0, y, SPLIT_X-4, (HEATING_Y-4-y)/lineh);
        y+=lines*lineh+6;
        if (i<count-1) gfx.drawHLine(0, y-5, SPLIT_X);
    }
}

void DrawReading(const char *label, const char *value, int y)
{
    Text(label, FONT_LABEL, WEATHER_CX, y, TEXT_CENTRE);
    Text(value, FONT_BODY, WEATHER_CX, y+14, TEXT_CENTRE);
}

void DrawWeather(void)
{
    char buf[32], lo[8], hi[8];
    int y;

    Text(weather.place, FONT_BODY, WEATHER_CX, 5, TEXT_CENTRE);

    if (!weather.ok)
    {
        Text("Unavailable", FONT_BODY, WEATHER_CX, HEIGHT/2-6, TEXT_CENTRE);
        return;
    }

    //big current temperature, 24h min - max below
    FormatTemp(lo, sizeof(lo), weather.temp);
    snprintf(buf, sizeof(buf), "%s" DEG "C", lo);
    Text(buf, FONT_BIG, WEATHER_CX, HEADER_H+7, TEXT_CENTRE);

    FormatTemp(lo, sizeof(lo), weather.tmin);
    FormatTemp(hi, sizeof(hi), weather.tmax);
    snprintf(buf, sizeof(buf), "%s" DEG "C - %s" DEG "C", lo, hi);
    Text(buf, FONT_BODY, WEATHER_CX, HEADER_H+50, TEXT_CENTRE);

    //narrow panel, so label above value
    y=HEADER_H+78;
    snprintf(buf, sizeof(buf), "%.0f mph", weather.wind);
    DrawReading("Wind", buf, y);

    y+=44;
    snprintf(buf, sizeof(buf), "%.0f hPa", weather.pressure);
    DrawReading("Pressure", buf, y);

    y+=44;
    DrawReading("Rain 1hr", weather.raintype, y);
    if (strcmp(weather.raintype, "No rain")!=0)
    {
        snprintf(buf, sizeof(buf), "%d%%", weather.rain);
        Text(buf, FONT_BODY, WEATHER_CX, y+30, TEXT_CENTRE);
    }
}

//label at x0, value right aligned to x1, value NAN shows as --
void DrawHeatCell(const char *label, float value, const char *fmt, bool deg, int x0, int x1, int y)
{
    char buf[16];

    Text(label, FONT_LABEL, x0, y+2);
    if (isnan(value)) strlcpy(buf, "--", sizeof(buf));
    else
    {
        snprintf(buf, sizeof(buf), fmt, value);
        if (deg) strlcat(buf, DEG "C", sizeof(buf));
    }
    Text(buf, FONT_BODY, x1, y, TEXT_RIGHT);
}

void DrawHeating(void)
{
    const int y=HEATING_Y+20, mid=SPLIT_X/2;

    gfx.drawHLine(0, HEATING_Y-2, SPLIT_X);
    gfx.drawHLine(0, HEATING_Y-1, SPLIT_X);
    Text("Heating", FONT_BODY, 0, HEATING_Y+3);

    if (!heating.ok)
    {
        Text("Unavailable", FONT_BODY, SPLIT_X-4, HEATING_Y+3, TEXT_RIGHT);
        return;
    }

    DrawHeatCell("Room", heating.room, "%.1f", true, 0, mid-8, y);
    DrawHeatCell("HW", heating.hw, "%.1f", true, mid+4, SPLIT_X-4, y);
    Text("Status", FONT_LABEL, 0, y+20);
    Text(heating.state, FONT_BODY, mid-8, y+18, TEXT_RIGHT);
    DrawHeatCell("Pressure", heating.press, "%.1f bar", false, mid+4, SPLIT_X-4, y+18);
}

//empty the screen ready for a new layout, text positioned by its top
void NewScreen(void)
{
    gfx.clearBuffer();
    gfx.setDrawColor(1);
    gfx.setFontMode(1);     //transparent text background
    gfx.setFontPosTop();
}

void DrawScreen(int count)
{
    NewScreen();
    DrawHeadlines(count);
    DrawHeating();
    DrawWeather();

    gfx.drawHLine(0, HEADER_H-2, WIDTH);
    gfx.drawHLine(0, HEADER_H-1, WIDTH);
    gfx.drawVLine(SPLIT_X, 0, HEIGHT);
    gfx.ToFrameBuffer();
}

void DrawMessage(const char *msg)
{
    NewScreen();
    gfx.setFont(FONT_BODY);
    Text(msg, FONT_BODY, WIDTH/2, (HEIGHT-gfx.getAscent())/2, TEXT_CENTRE);
    gfx.ToFrameBuffer();
}

// ----------------------------------------------------------------------------
// Sleep until next refresh, setup() runs again on wake
// ----------------------------------------------------------------------------

void Sleep(uint64_t us)
{
    WiFi.disconnect(true);
    WiFi.mode(WIFI_OFF);
    epd.sleep();
    DBG("Sleeping for %u mins\r\n", (unsigned int)(us/60000000ULL));
    //not Serial.flush(): on core 2.0.6 USB CDC it waits forever when no host is reading (on battery),
    //so the board never got to sleep and never refreshed again. A short delay lets a connected host drain it.
#ifdef DEBUG
    delay(100);
#endif
#ifdef LILIGO
    //park the display pins so nothing floats or back-powers the panel, held through sleep
    SPI.endTransaction();       //IfInit leaves a transaction open, which holds the bus lock SPI.end() waits for
    SPI.end();
    pinMode(SCK, OUTPUT);   digitalWrite(SCK, LOW);
    pinMode(MOSI, OUTPUT);  digitalWrite(MOSI, LOW);
    digitalWrite(CS, HIGH);     //deselected
    digitalWrite(DC, LOW);
    digitalWrite(RST, HIGH);    //low would reset/wake the controller
    digitalWrite(PWR_PIN, LOW); //cut panel power if wired, the image is retained
    for (int pin : {SCK, MOSI, CS, DC, RST, PWR_PIN}) gpio_hold_en((gpio_num_t)pin);
    gpio_deep_sleep_hold_en();
    //power domains are left on auto: IDF already powers down everything the timer wakeup doesn't need,
    //and forcing RTC fast mem off loses the wake stub so the S3 never comes back
#endif
    esp_sleep_enable_timer_wakeup(us);
    esp_deep_sleep_start();
}

// ----------------------------------------------------------------------------
// Watchdog: if a wake cycle hangs anywhere (network, display busy, serial) go to
// sleep anyway so the next refresh still happens. Runs in the high priority
// esp_timer task, so it preempts a stuck setup().
// ----------------------------------------------------------------------------

#define WATCHDOG_US     (3ULL*60*1000000)   //longest a wake cycle may take

void WatchdogExpired(void *arg)
{
#ifdef LILIGO
    digitalWrite(PWR_PIN, LOW); //cut panel power, same as a normal sleep
    gpio_hold_en((gpio_num_t)PWR_PIN);
    gpio_deep_sleep_hold_en();
#endif
    esp_sleep_enable_timer_wakeup(RETRY_US);
    esp_deep_sleep_start();
}

void StartWatchdog(void)
{
    static esp_timer_handle_t timer;
    const esp_timer_create_args_t args={.callback=WatchdogExpired, .arg=NULL, .dispatch_method=ESP_TIMER_TASK, .name="sleepwd"};

    if (esp_timer_create(&args, &timer)==ESP_OK) esp_timer_start_once(timer, WATCHDOG_US);
}

// ----------------------------------------------------------------------------
// Initialization
// ----------------------------------------------------------------------------

void setup() {
    int count=0;

    StartWatchdog();
#ifdef DEBUG
    Serial.begin(115200);
    delay(2000); // give native USB CDC time to re-enumerate so boot output is not lost
#endif
    DBG("-BOOT- reset %d, wake %d\r\n", (int)esp_reset_reason(), (int)esp_sleep_get_wakeup_cause());
#ifdef LILIGO
    ReadBattery();
#endif

    if (epd.Init() != 0) {
        DBG("e-Paper init failed\r\n");
        Sleep(RETRY_US);
    }
    SetRotate(ROTATE_90);

    if (ConnectWiFi())
    {
        configTzTime(TIMEZONE, NTP_SERVER); //syncs in the background while we fetch
        count=FetchHeadlines();
        FetchWeather();
        FetchHeating();
        GetFetchTime();
    }

    if (count>0 || weather.ok || heating.ok)
    {
        DrawScreen(count);
        ShowScreen();
        Sleep((count>0 && weather.ok && heating.ok) ? REFRESH_US : RETRY_US);
    }

    DrawMessage(WiFi.status()==WL_CONNECTED ? "Could not load any data" : "WiFi connection failed");
    ShowScreen();
    Sleep(RETRY_US);
}



// ----------------------------------------------------------------------------
// Main control loop (not reached, device deep sleeps between refreshes)
// ----------------------------------------------------------------------------

void loop()
{
}
