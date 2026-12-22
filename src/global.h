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