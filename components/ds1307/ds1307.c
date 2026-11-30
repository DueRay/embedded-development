#include "ds1307.h"
#include "i2c_bus.h"

#define REG_SECONDS  0x00
#define CH_BIT       0x80    // Clock Halt у регістрі секунд
#define HOUR_12H     0x40    // 12-годинний режим у регістрі годин
#define HOUR_PM      0x20

static i2c_bus_dev_t s_dev;

static inline uint8_t bcd2bin(uint8_t v) { return (v >> 4) * 10 + (v & 0x0F); }
static inline uint8_t bin2bcd(uint8_t v) { return ((v / 10) << 4) | (v % 10); }

esp_err_t ds1307_init(uint32_t scl_hz)
{
    if (s_dev) {
        return ESP_OK;
    }
    if (scl_hz > DS1307_MAX_SCL_HZ) {
        scl_hz = DS1307_MAX_SCL_HZ;
    }
    return i2c_bus_add_device(DS1307_ADDR, scl_hz, &s_dev);
}

static bool is_leap(uint16_t y)
{
    return (y % 4 == 0 && y % 100 != 0) || y % 400 == 0;
}

uint8_t ds1307_days_in_month(uint16_t year, uint8_t month)
{
    static const uint8_t dim[12] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    if (month < 1 || month > 12) {
        return 0;
    }
    return (month == 2 && is_leap(year)) ? 29 : dim[month - 1];
}

bool ds1307_time_is_valid(const ds1307_time_t *t)
{
    return t->year >= 2000 && t->year <= 2099 &&
           t->month >= 1 && t->month <= 12 &&
           t->day >= 1 && t->day <= ds1307_days_in_month(t->year, t->month) &&
           t->hour <= 23 && t->min <= 59 && t->sec <= 59;
}

/* Кількість днів від 1970-01-01 до дати (алгоритм days_from_civil, H. Hinnant) */
static int32_t days_from_civil(int32_t y, uint32_t m, uint32_t d)
{
    y -= m <= 2;
    const int32_t era = (y >= 0 ? y : y - 399) / 400;
    const uint32_t yoe = (uint32_t)(y - era * 400);                       // 0..399
    const uint32_t doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;  // 0..365
    const uint32_t doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;           // 0..146096
    return era * 146097 + (int32_t)doe - 719468;
}

uint32_t ds1307_to_unix(const ds1307_time_t *t)
{
    int32_t days = days_from_civil(t->year, t->month, t->day);
    return (uint32_t)days * 86400u + t->hour * 3600u + t->min * 60u + t->sec;
}

void ds1307_from_unix(uint32_t ts, ds1307_time_t *t)
{
    uint32_t days = ts / 86400u;
    uint32_t rem  = ts % 86400u;
    t->hour = rem / 3600u;
    t->min  = (rem % 3600u) / 60u;
    t->sec  = rem % 60u;

    /* Обернений алгоритм civil_from_days */
    int32_t z = (int32_t)days + 719468;
    const int32_t era = z / 146097;
    const uint32_t doe = (uint32_t)(z - era * 146097);
    const uint32_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    const uint32_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    const uint32_t mp  = (5 * doy + 2) / 153;
    t->day   = doy - (153 * mp + 2) / 5 + 1;
    t->month = mp < 10 ? mp + 3 : mp - 9;
    t->year  = (uint16_t)((int32_t)yoe + era * 400 + (t->month <= 2));
}

esp_err_t ds1307_get_time(ds1307_time_t *t, bool *halted)
{
    uint8_t d[7];
    esp_err_t err = i2c_bus_read_reg(s_dev, REG_SECONDS, d, sizeof(d));
    if (err != ESP_OK) {
        return err;
    }

    t->sec = bcd2bin(d[0] & 0x7F);
    t->min = bcd2bin(d[1] & 0x7F);
    if (d[2] & HOUR_12H) {
        uint8_t h = bcd2bin(d[2] & 0x1F) % 12;          // 12 AM = 0 год
        t->hour = h + ((d[2] & HOUR_PM) ? 12 : 0);
    } else {
        t->hour = bcd2bin(d[2] & 0x3F);
    }
    /* d[3] - день тижня, не потрібен */
    t->day   = bcd2bin(d[4] & 0x3F);
    t->month = bcd2bin(d[5] & 0x1F);
    t->year  = 2000 + bcd2bin(d[6]);

    *halted = (d[0] & CH_BIT) != 0;
    return ESP_OK;
}

esp_err_t ds1307_set_time(const ds1307_time_t *t)
{
    if (!ds1307_time_is_valid(t)) {
        return ESP_ERR_INVALID_ARG;
    }
    /* День тижня: 1970-01-01 - четвер. DS1307 рахує 1..7, 1 = неділя. */
    uint32_t days = ds1307_to_unix(t) / 86400u;
    uint8_t wday = (uint8_t)((days + 4) % 7) + 1;

    uint8_t d[7] = {
        bin2bcd(t->sec) & 0x7F,     // CH = 0: годинник іде
        bin2bcd(t->min),
        bin2bcd(t->hour),           // біт 6 = 0: 24-годинний режим
        wday,
        bin2bcd(t->day),
        bin2bcd(t->month),
        bin2bcd(t->year - 2000),
    };
    return i2c_bus_write_reg(s_dev, REG_SECONDS, d, sizeof(d));
}
