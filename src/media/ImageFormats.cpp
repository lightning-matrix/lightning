#include "media/ImageFormats.h"

#include "media/ImageFormatSupport.h"

QString ImageFormats::nameFilter(const QString &filter) const
{
    return lightning::imagefmt::extendImageNameFilter(filter);
}
