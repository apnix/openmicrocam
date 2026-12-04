/* libispalgo: API dispatcher for AE (0x14xx), AWB (0x18xx, 0x240f, 0x2c03..0x2c06) and AF (0x1cxx). */
#include "ae.h"
#include "af.h"
#include "awb.h"
#include "ispalgo.h"

int DrvAlgo_IF_ApiSet(int id, void *ae, void *awb, void *af, void *iq, unsigned len, void *data)
{
    (void)iq;
    if (id >= 0x1403 && id <= 0x1418)
        return ae_api_set(ae, id, len, data);
    if ((id >= 0x1802 && id <= 0x1809) || id == 0x240f || id == 0x2c03)
        return awb_api_set(awb, id, len, data);
    if (id >= 0x1c01 && id <= 0x1c2f)
        return af_api_set(af, id, len, data);
    return 0xf;
}

int DrvAlgo_IF_ApiGet(int id, void *ae, void *awb, void *af, void *iq, unsigned len, void *data)
{
    (void)iq;
    if (id >= 0x1401 && id <= 0x1419)
        return ae_api_get(ae, id, len, data);
    if ((id >= 0x1801 && id <= 0x1809) || (id >= 0x2c03 && id <= 0x2c06))
        return awb_api_get(awb, id, len, data);
    if (id >= 0x1c01 && id <= 0x1c30)
        return af_api_get(af, id, len, data);
    return 0xf;
}
