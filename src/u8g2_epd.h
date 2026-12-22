#ifndef U8G2_EPD_H
#define U8G2_EPD_H

#include <U8g2lib.h>

// U8g2 drawing onto an in-memory WIDTH x HEIGHT display. Nothing is sent to hardware:
// draw into the buffer as usual, then ToFrameBuffer() copies it into the e-paper frame
// buffer (which applies the screen rotation) ready for ShowScreen().
class U8G2_EPD : public U8G2
{
public:
    U8G2_EPD(void);
    void ToFrameBuffer(void);
};

#endif
