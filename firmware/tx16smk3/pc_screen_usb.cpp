/*
 * USB device of the PC Screen mode: ST's serial port class (USBD_CDC) for the
 * picture, and a joystick. The joystick is EdgeTX's own: same description, same
 * reports, sent by the mixer task just like in USB joystick mode.
 *
 * License GPLv2: http://www.gnu.org/licenses/gpl-2.0.html
 */

#include "pc_screen.h"
#include "pc_screen_desc.h"

#include "stm32_hal_ll.h"
#include "stm32_hal.h"

extern "C" {
#include "usbd_conf.h"
#include "usbd_core.h"
#include "usbd_ctlreq.h"
#include "usbd_cdc.h"
}

#include "edgetx.h"
#include "usb_joystick.h"

using namespace pcscreen;

extern USBD_HandleTypeDef hUsbDevice;

// Requests of the HID class
#define HID_GET_IDLE     0x02
#define HID_GET_PROTOCOL 0x03
#define HID_SET_IDLE     0x0A
#define HID_SET_PROTOCOL 0x0B

static volatile bool hidOpen = false;
static volatile bool hidBusy = false;
static uint8_t hidReport[HID_MAX_REPORT] __ALIGNED(4);
static uint8_t hidIdle, hidProtocol, hidAltSetting;
static uint8_t configDesc[MAX_CONFIG_DESC] __ALIGNED(4);
static uint8_t hidDesc[HID_DESC_SIZE] __ALIGNED(4);

static uint8_t classInit(USBD_HandleTypeDef* pdev, uint8_t cfgidx)
{
  uint8_t ret = USBD_CDC.Init(pdev, cfgidx);
  if (ret != USBD_OK) return ret;

  pdev->ep_in[HID_ENDPOINT & 0x0F].bInterval = 1;
  USBD_LL_OpenEP(pdev, HID_ENDPOINT, USBD_EP_TYPE_INTR, usbReportSize());
  pdev->ep_in[HID_ENDPOINT & 0x0F].is_used = 1;
  hidBusy = false;
  hidOpen = true;
  return USBD_OK;
}

static uint8_t classDeInit(USBD_HandleTypeDef* pdev, uint8_t cfgidx)
{
  hidOpen = false;
  USBD_LL_CloseEP(pdev, HID_ENDPOINT);
  pdev->ep_in[HID_ENDPOINT & 0x0F].is_used = 0;
  pdev->ep_in[HID_ENDPOINT & 0x0F].bInterval = 0;
  return USBD_CDC.DeInit(pdev, cfgidx);
}

static uint8_t hidSetup(USBD_HandleTypeDef* pdev, USBD_SetupReqTypedef* req)
{
  static uint8_t noStatus[2] = {0, 0};
  const uint8_t type = req->bmRequest & USB_REQ_TYPE_MASK;

  if (type == USB_REQ_TYPE_CLASS) {
    switch (req->bRequest) {
      case HID_SET_PROTOCOL:
        hidProtocol = req->wValue;
        return USBD_OK;
      case HID_GET_PROTOCOL:
        USBD_CtlSendData(pdev, &hidProtocol, 1);
        return USBD_OK;
      case HID_SET_IDLE:
        hidIdle = req->wValue >> 8;
        return USBD_OK;
      case HID_GET_IDLE:
        USBD_CtlSendData(pdev, &hidIdle, 1);
        return USBD_OK;
    }
  } else if (type == USB_REQ_TYPE_STANDARD) {
    switch (req->bRequest) {
      case USB_REQ_GET_DESCRIPTOR: {
        const usbReport_t desc = usbReportDesc();
        if ((req->wValue >> 8) == 0x22) {
          USBD_CtlSendData(pdev, desc.ptr, MIN(desc.size, req->wLength));
          return USBD_OK;
        }
        if ((req->wValue >> 8) == 0x21) {
          hidDescriptor(hidDesc, desc.size);
          USBD_CtlSendData(pdev, hidDesc, MIN(HID_DESC_SIZE, req->wLength));
          return USBD_OK;
        }
        break;
      }
      case USB_REQ_GET_STATUS:
        USBD_CtlSendData(pdev, noStatus, 2);
        return USBD_OK;
      case USB_REQ_GET_INTERFACE:
        USBD_CtlSendData(pdev, &hidAltSetting, 1);
        return USBD_OK;
      case USB_REQ_SET_INTERFACE:
        hidAltSetting = req->wValue;
        return USBD_OK;
    }
  }

  USBD_CtlError(pdev, req);
  return USBD_FAIL;
}

static uint8_t classSetup(USBD_HandleTypeDef* pdev, USBD_SetupReqTypedef* req)
{
  const uint8_t recipient = req->bmRequest & 0x1F;
  const uint8_t index = LOBYTE(req->wIndex);
  if (recipient == USB_REQ_RECIPIENT_INTERFACE && index == HID_INTERFACE)
    return hidSetup(pdev, req);
  if (recipient == USB_REQ_RECIPIENT_ENDPOINT && index == HID_ENDPOINT) {
    if (req->bRequest == USB_REQ_CLEAR_FEATURE) return USBD_OK;
    USBD_CtlError(pdev, req);
    return USBD_FAIL;
  }
  return USBD_CDC.Setup(pdev, req);
}

static uint8_t classRxReady(USBD_HandleTypeDef* pdev)
{
  return USBD_CDC.EP0_RxReady(pdev);
}

static uint8_t classDataIn(USBD_HandleTypeDef* pdev, uint8_t epnum)
{
  if ((epnum & 0x0F) != (HID_ENDPOINT & 0x0F))
    return USBD_CDC.DataIn(pdev, epnum);
  hidBusy = false;
  return USBD_OK;
}

static uint8_t classDataOut(USBD_HandleTypeDef* pdev, uint8_t epnum)
{
  return USBD_CDC.DataOut(pdev, epnum);
}

static uint8_t classSof(USBD_HandleTypeDef* pdev)
{
  return USBD_CDC.SOF(pdev);
}

static uint8_t* classConfig(uint16_t* length)
{
  uint16_t serialSize = 0;
  const uint8_t* serial = USBD_CDC.GetFSConfigDescriptor(&serialSize);
  *length = compositeConfig(configDesc, serial, serialSize,
                            usbReportDesc().size, usbReportSize(),
                            USBD_IDX_INTERFACE_STR);
  return configDesc;
}

static uint8_t* classQualifier(uint16_t* length)
{
  return USBD_CDC.GetDeviceQualifierDescriptor(length);
}

USBD_ClassTypeDef pcScreenUsbClass = {
    classInit,    classDeInit, classSetup, nullptr,     classRxReady,
    classDataIn,  classDataOut, classSof,  nullptr,     nullptr,
    classConfig,  classConfig, classConfig, classQualifier,
};

// Called by the mixer task. The USB interrupt and the picture's task use the same
// hardware, so they have to be kept out for a moment.
void pcScreenSendReport(const uint8_t* report, uint16_t size)
{
  if (!report || !size || size > HID_MAX_REPORT) return;
  taskENTER_CRITICAL();
  if (hidOpen && !hidBusy && hUsbDevice.dev_state == USBD_STATE_CONFIGURED) {
    memcpy(hidReport, report, size);
    hidBusy = true;
    USBD_LL_Transmit(&hUsbDevice, HID_ENDPOINT, hidReport, size);
  }
  taskEXIT_CRITICAL();
}
