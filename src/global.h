#define LILIGO 1

#ifndef LILIGO
    #define BUSY 16
    #define RST 17
    #define CS 21
    #define DC 20
    #define SCK 36
    #define MOSI 35
#else
    #define BUSY 12
    #define RST 1
    #define CS 11
    #define DC 10
    #define SCK 9
    #define MOSI 21
#endif

// Debug output over USB serial: comment out DEBUG to remove it all, and the
// boot delay that waits for USB, so each wake is shorter and uses less battery
//#define DEBUG 1

#ifdef DEBUG
    #define DBG(...)    Serial.printf(__VA_ARGS__)
#else
    #define DBG(...)    do {} while (0)
#endif
