/**
 * X8H7 RTC driver
 */

#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_device.h>
#include <linux/platform_device.h>
#include <linux/rtc.h>
#include <linux/slab.h>
#include <linux/wait.h>

#include "x8h7.h"

#define DRIVER_NAME "x8h7_rtc"
#define DEVICE_NAME "x8h7_rtc"

//#define DEBUG
#include "debug.h"

// Peripheral code
#define X8H7_RTC_PERIPH 0x06
// Op code
#define X8H7_RTC_SET_DATE   0x01
#define X8H7_RTC_GET_DATE   0x02
#define X8H7_RTC_SET_ALARM  0x11
#define X8H7_RTC_GET_ALARM  0x12
#define X8H7_RTC_ALARM_IEN  0x13
#define X8H7_RTC_ALARM_INT  0x14

struct x8h7_rtc {
  struct rtc_device  *rtc;
  int                 alarm_enabled;
  int                 alarm_pending;
  wait_queue_head_t   wait;
  int                 rx_cnt;
  x8h7_pkt_t          rx_pkt;
};

static void x8h7_rtc_hook(void *priv, x8h7_pkt_t *pkt)
{
  struct x8h7_rtc  *rtc = (struct x8h7_rtc*)priv;

  if ((pkt->peripheral == X8H7_RTC_PERIPH) &&
      (pkt->opcode == X8H7_RTC_ALARM_INT) &&
      (pkt->size == 1)) {
    rtc->alarm_pending = 1;
    rtc_update_irq(rtc->rtc, 1, RTC_IRQF | RTC_AF);
  } else {
    memcpy(&rtc->rx_pkt, pkt, sizeof(x8h7_pkt_t));
    rtc->rx_cnt++;
    wake_up_interruptible(&rtc->wait);
  }
}

static int x8h7_rtc_pkt_get(struct x8h7_rtc *rtc)
{
  long ret;

  ret = wait_event_interruptible_timeout(rtc->wait,
                                         rtc->rx_cnt != 0,
                                         X8H7_RX_TIMEOUT);
  if (!ret) {
    DBG_ERROR("timeout expired");
    return -1;
  }
  rtc->rx_cnt--;
  return 0;
}

/* One reply slot and one counter are shared by the date and the alarm. A
 * reply that arrives after its reader's X8H7_RX_TIMEOUT has expired leaves
 * the counter at 1, so the next reader is handed the previous request's
 * answer. Stale replies are dropped before sending, and the wait runs against
 * a deadline for a reply with the expected opcode.
 */
static void x8h7_rtc_pkt_flush(struct x8h7_rtc *rtc)
{
  int dropped = 0;

  while (rtc->rx_cnt != 0) {
    rtc->rx_cnt--;
    dropped++;
  }

  if (dropped)
    DBG_ERROR("dropped %d stale reply/replies before asking\n", dropped);
}

/* The date read waits this long for its reply. The alarm read keeps the
 * original single X8H7_RX_TIMEOUT: current H7 firmware does not answer
 * GET_ALARM, and the RTC core reads the alarm while registering the device,
 * so a longer wait there would only delay that failure at every boot.
 */
#define X8H7_RTC_REPLY_MS 1500

static int x8h7_rtc_pkt_get_matching(struct x8h7_rtc *rtc, uint8_t opcode,
                                     unsigned long timeout)
{
  unsigned long deadline = jiffies + timeout;

  do {
    if (x8h7_rtc_pkt_get(rtc) == 0) {
      if ((rtc->rx_pkt.peripheral == X8H7_RTC_PERIPH) &&
          (rtc->rx_pkt.opcode == opcode))
        return 0;

      DBG_ERROR("discarding a reply for opcode %d while waiting for %d\n",
                rtc->rx_pkt.opcode, opcode);
    }
  } while (time_before(jiffies, deadline));

  return -ETIMEDOUT;
}

/* The STM32 RTC numbers weekdays 1 (Monday) to 7 (Sunday) and the H7
 * firmware passes the value through unchanged. Linux numbers them 0 (Sunday)
 * to 6, so without this a Sunday is written as 0, which the RTC does not
 * define, and read back as 7, which Linux does not.
 */
static inline uint8_t x8h7_wday_to_chip(int tm_wday)
{
  return (tm_wday == 0) ? 7 : (uint8_t)tm_wday;
}

static inline int x8h7_wday_from_chip(uint8_t w)
{
  return (w == 7) ? 0 : (int)w;
}

static int x8h7_rtc_read_time(struct device *dev, struct rtc_time *tm)
{
  struct x8h7_rtc *rtc = dev_get_drvdata(dev);
  int rc;

  DBG_PRINT("\n");
  x8h7_rtc_pkt_flush(rtc);
  x8h7_pkt_send_sync(X8H7_RTC_PERIPH, X8H7_RTC_GET_DATE, 0, NULL);
  rc = x8h7_rtc_pkt_get_matching(rtc, X8H7_RTC_GET_DATE,
                                 msecs_to_jiffies(X8H7_RTC_REPLY_MS));
  if (rc < 0)
    return rc;

  /* Returning 0 here would hand the caller whatever its rtc_time already
   * held, reported as the current time.
   */
  if (rtc->rx_pkt.size != 7) {
    DBG_ERROR("date reply carries %d bytes, expected 7\n", rtc->rx_pkt.size);
    return -EIO;
  }

  tm->tm_sec  = rtc->rx_pkt.data[0x00];
  tm->tm_min  = rtc->rx_pkt.data[0x01];
  tm->tm_hour = rtc->rx_pkt.data[0x02];
  tm->tm_mday = rtc->rx_pkt.data[0x03];
  tm->tm_mon  = rtc->rx_pkt.data[0x04];
  tm->tm_year = rtc->rx_pkt.data[0x05] + 100;
  tm->tm_wday = x8h7_wday_from_chip(rtc->rx_pkt.data[0x06]);

  return 0;
}

static int x8h7_rtc_set_time(struct device *dev, struct rtc_time *tm)
{
  uint8_t   data[7];

  DBG_PRINT("%02d:%02d:%02d %d/%d/%d\n",
            tm->tm_hour, tm->tm_min, tm->tm_sec,
            tm->tm_year, tm->tm_mon, tm->tm_mday);

  data[0x00] = tm->tm_sec ;
  data[0x01] = tm->tm_min ;
  data[0x02] = tm->tm_hour;
  data[0x03] = tm->tm_mday;
  data[0x04] = tm->tm_mon ;
  data[0x05] = tm->tm_year - 100;
  data[0x06] = x8h7_wday_to_chip(tm->tm_wday);

  x8h7_pkt_send_sync(X8H7_RTC_PERIPH, X8H7_RTC_SET_DATE, 7, data);

  return 0;
}

/*
struct rtc_wkalrm {
  unsigned char enabled;  // 0 = alarm disabled, 1 = alarm enabled
  unsigned char pending;  // 0 = alarm not pending, 1 = alarm pending
  struct rtc_time time;   // time the alarm is set to
};
*/
int x8h7_rtc_read_alarm(struct device *dev, struct rtc_wkalrm *wa)
{
  struct x8h7_rtc *rtc = dev_get_drvdata(dev);
  int rc;

  DBG_PRINT("\n");

  wa->enabled = rtc->alarm_enabled;
  wa->pending = rtc->alarm_pending;

  x8h7_rtc_pkt_flush(rtc);
  x8h7_pkt_send_sync(X8H7_RTC_PERIPH, X8H7_RTC_GET_ALARM, 0, NULL);
  rc = x8h7_rtc_pkt_get_matching(rtc, X8H7_RTC_GET_ALARM, X8H7_RX_TIMEOUT);
  if (rc < 0)
    return rc;

  if (rtc->rx_pkt.size != 7) {
    DBG_ERROR("alarm reply carries %d bytes, expected 7\n", rtc->rx_pkt.size);
    return -EIO;
  }

  wa->time.tm_sec  = rtc->rx_pkt.data[0x00];
  wa->time.tm_min  = rtc->rx_pkt.data[0x01];
  wa->time.tm_hour = rtc->rx_pkt.data[0x02];
  wa->time.tm_mday = rtc->rx_pkt.data[0x03];
  wa->time.tm_mon  = rtc->rx_pkt.data[0x04];
  wa->time.tm_year = rtc->rx_pkt.data[0x05] + 100;
  wa->time.tm_wday = x8h7_wday_from_chip(rtc->rx_pkt.data[0x06]);

  return rtc_valid_tm(&wa->time);
}

int x8h7_rtc_set_alarm(struct device *dev, struct rtc_wkalrm *wa)
{
  struct x8h7_rtc  *rtc = dev_get_drvdata(dev);
  uint8_t           data[7];

  DBG_PRINT("%02d:%02d:%02d %d/%d/%d ena %d pending %d\n",
            wa->time.tm_hour, wa->time.tm_min, wa->time.tm_sec,
            wa->time.tm_year, wa->time.tm_mon, wa->time.tm_mday,
            wa->enabled, wa->pending);
  data[0x00] = wa->time.tm_sec ;
  data[0x01] = wa->time.tm_min ;
  data[0x02] = wa->time.tm_hour;
  data[0x03] = wa->time.tm_mday;
  data[0x04] = wa->time.tm_mon ;
  data[0x05] = wa->time.tm_year - 100;
  data[0x06] = x8h7_wday_to_chip(wa->time.tm_wday);

  x8h7_pkt_send_sync(X8H7_RTC_PERIPH, X8H7_RTC_SET_ALARM, 7, data);

  if (!wa->enabled) {
    rtc->alarm_pending = 0;
  }
  rtc->alarm_enabled = wa->enabled;
  return 0;
}

int x8h7_rtc_alarm_irq_enable(struct device *dev, unsigned int enabled)
{
  struct x8h7_rtc  *rtc = dev_get_drvdata(dev);
  uint8_t           data[1];

  rtc->alarm_enabled = enabled;

  if (enabled) {
    data[0] = RTC_AF;
  } else {
    data[0] = ~RTC_AF;
  }
  x8h7_pkt_send_sync(X8H7_RTC_PERIPH, X8H7_RTC_ALARM_IEN, 1, data);
  return 0;
}

static const struct rtc_class_ops x8h7_rtc_ops = {
  .read_time        = x8h7_rtc_read_time,
  .set_time         = x8h7_rtc_set_time,
#if 0
  .read_alarm       = x8h7_rtc_read_alarm,
  .set_alarm        = x8h7_rtc_set_alarm,
  .alarm_irq_enable	= x8h7_rtc_alarm_irq_enable,
#endif
};

static int x8h7_rtc_probe(struct platform_device *pdev)
{
  struct x8h7_rtc  *p;
  int               err = -ENOMEM;

  p = devm_kzalloc(&pdev->dev, sizeof(*p), GFP_KERNEL);
  if (!p) {
    goto out;
  }

  init_waitqueue_head(&p->wait);

  platform_set_drvdata(pdev, p);

  p->rtc = devm_rtc_device_register(&pdev->dev, DEVICE_NAME,
                                    &x8h7_rtc_ops, THIS_MODULE);
  if (IS_ERR(p->rtc)) {
    err = PTR_ERR(p->rtc);
    goto out;
  }

  x8h7_hook_set(X8H7_RTC_PERIPH, x8h7_rtc_hook, p);

  err = 0;
out:
  return err;
}

static const struct of_device_id x8h7_rtc_dt_ids[] = {
  { .compatible = "portenta,x8h7_rtc", },
  { /* sentinel */ },
};
MODULE_DEVICE_TABLE(of, x8h7_rtc_dt_ids);

static struct platform_driver x8h7_rtc_driver = {
  .driver = {
    .name           = DRIVER_NAME,
    .of_match_table = of_match_ptr(x8h7_rtc_dt_ids),
  },
  .probe = x8h7_rtc_probe,
};

module_platform_driver(x8h7_rtc_driver);

MODULE_AUTHOR("Massimiliano Agneni <massimiliano@iptronix.com");
MODULE_DESCRIPTION("Arduino Portenta X8 RTC driver");
MODULE_LICENSE("GPL v2");
