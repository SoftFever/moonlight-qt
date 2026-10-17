// Stand-ins for the SDL-thread side of clipboard sync, which the channel test does not run
#include "clipboardstate.h"

void Clipboard::postToSdl(SdlNotification* notification)
{
    delete notification;
}

void Clipboard::showNotice(const QString&, int)
{
}
