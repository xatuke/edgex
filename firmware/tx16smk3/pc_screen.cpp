/*
 * PC screen streaming: shows a computer's screen, sent over USB, on the LCD.
 *
 * USB interrupt -> Receiver (frames, in SDRAM)
 *   -> pcScreenTask: hardware JPEG decoder, fed and emptied by the MDMA
 *     -> strips of 16 lines in fast RAM
 *     -> DMA2D converts each strip to RGB565, also in fast RAM
 *     -> MDMA copies the finished lines to the hidden frame buffer
 *       -> LTDC shows that buffer from the next vertical blank on
 *
 * Or, with less delay (WRITE_BEAM): the finished lines go to the buffer that is
 * being shown, just before the LCD gets there. See pc_screen_beam.h.
 *
 * The SDRAM is 16 bits wide and also holds the code and the picture being
 * shown, so only compressed data and finished pixels go there. The DMA2D works
 * through YCbCr data in 8x8 blocks, and scattered short writes are what an SDRAM
 * is slowest at. Whole lines take a fraction of the time.
 *
 * To lose no time, decoding starts as soon as the first part of a frame is there,
 * and keeps up with the rest while it arrives.
 *
 * The task runs just above the UI, and below the mixer and audio: streaming can
 * not delay the controls.
 *
 * License GPLv2: http://www.gnu.org/licenses/gpl-2.0.html
 */

#include "pc_screen.h"
#include "pc_screen_beam.h"
#include "pc_screen_rx.h"

#include "stm32_hal_ll.h"
#include "stm32_hal.h"

extern "C" {
#include "usbd_conf.h"
#include "usbd_core.h"
#include "usbd_cdc.h"
}

#include "edgetx.h"
#include "inactivity_timer.h"
#include "tasks.h"
#include "timers_driver.h"

using namespace pcscreen;

extern USBD_HandleTypeDef hUsbDevice;
extern PCD_HandleTypeDef hpcd_USB_OTG;
extern USBD_ClassTypeDef pcScreenUsbClass;

#define PC_SCREEN_STACK_SIZE 512  // words
#define STREAM_TIMEOUT_MS    2000
#define DECODE_TIMEOUT_US    40000
#define DMA2D_TIMEOUT_US     50000
#define DATA_TIMEOUT_US      200000
#define VBLANK_TIMEOUT_MS    50

constexpr uint32_t MCU_BYTES = 384;  // 4:2:0: 4 Y + Cb + Cr blocks of 64
constexpr uint32_t STRIP_BYTES = SCREEN_W / MCU * MCU_BYTES;

static uint8_t rxMemory[SLOT_SIZE * SLOTS] __SDRAM __ALIGNED(32);

// One is written while the other is being shown. Each SDRAM bank keeps its own
// row open, so having them in different banks saves a lot of row changes: the
// second one is in the memory reserved after the heap (TARGET_EXTRAM_RESERVED).
extern "C" uint16_t _heap_end[];
static uint16_t frameBufferA[SCREEN_W * SCREEN_H] __SDRAM __ALIGNED(128);
static uint16_t* const frameBuffers[2] = {frameBufferA, _heap_end};

// These are never touched by the CPU, so its cache does not matter
static uint8_t yuvStrips[2][STRIP_BYTES] __DMA;
static uint16_t rgbStrips[2][SCREEN_W * MCU] __DMA __ALIGNED(128);

static Receiver rx;
static task_handle_t pcScreenTaskId;
TASK_DEFINE_STACK(pcScreenStack, PC_SCREEN_STACK_SIZE);

static volatile bool usbActive = false;
static volatile bool userHidden = false;
static volatile bool uiHold = false;  // the UI needs the LCD now
static volatile bool wantDisplay = false;
static volatile bool displayGranted = false;

static Status status;  // being sent
static Status nextStatus;
static bool statusPending = false;

// About the current frame
static DecodeError decodeError;
static uint32_t copyUs, jpegUs, convertUs, writeUs, dataUs;
static uint32_t frameGeneration;  // of the receiver
static bool frameHandled = false;  // only its release is left to do
static uint8_t underruns = 0;

static WritePath writePath = WRITE_MDMA;
static bool beamMode = false;  // WRITE_BEAM

// About the current frame, if it is drawn in front of the beam
static bool racing = false;
static Beam beam;
static BeamPlan beamPlan;
static uint32_t gateUs;  // time spent waiting for the beam
static int32_t beamLines;  // see Status::beamUs
static uint32_t blockNs = 9700;  // decoding time, follows what is measured
constexpr uint32_t BYTE_NS = 1040;  // USB
static uint32_t wantedClock = 0;   // of the LCD, by the computer. 0: the normal one
static uint32_t currentClock = 0;

// ---------------------------------------------------------------------------
// USB. These run in the USB interrupt, or with it masked.
// ---------------------------------------------------------------------------

static void armReception()
{
  uint32_t size = rx.armSize();
  if (!size) return;  // all slots are full: release() arms again
  uint8_t* ptr = rx.armPtr();
  USBD_CDC_SetRxBuffer(&hUsbDevice, ptr);
  USBD_LL_PrepareReceive(&hUsbDevice, CDC_OUT_EP, ptr, size);
}

static void sendPendingStatus()
{
  auto hcdc = (USBD_CDC_HandleTypeDef*)hUsbDevice.pClassData;
  if (!statusPending || !hcdc || hcdc->TxState) return;
  status = nextStatus;
  statusPending = false;
  USBD_CDC_SetTxBuffer(&hUsbDevice, (uint8_t*)&status, sizeof(status));
  USBD_CDC_TransmitPacket(&hUsbDevice);
}

static int8_t itfInit()
{
  // The class driver asks for the first packet by itself, into this buffer
  rx.reset(rxMemory);
  statusPending = false;
  USBD_CDC_SetTxBuffer(&hUsbDevice, (uint8_t*)&status, 0);
  USBD_CDC_SetRxBuffer(&hUsbDevice, rx.armPtr());
  return USBD_OK;
}

static int8_t itfDeInit() { return USBD_OK; }

static int8_t itfControl(uint8_t cmd, uint8_t* pbuf, uint16_t length)
{
  // The line settings mean nothing here, but computers read back what they set
  static uint8_t lineCoding[7] = {0x00, 0xC2, 0x01, 0x00, 0, 0, 8};
  if (length >= sizeof(lineCoding)) {
    if (cmd == CDC_SET_LINE_CODING) memcpy(lineCoding, pbuf, 7);
    if (cmd == CDC_GET_LINE_CODING) memcpy(pbuf, lineCoding, 7);
  }
  return USBD_OK;
}

static int8_t itfReceive(uint8_t*, uint32_t* len)
{
  if (rx.onData(*len)) {
    BaseType_t woken = pdFALSE;
    vTaskNotifyGiveFromISR(pcScreenTaskId._rtos_handle, &woken);
    portYIELD_FROM_ISR(woken);
  }
  armReception();
  return USBD_OK;
}

static int8_t itfTransmitCplt(uint8_t*, uint32_t*, uint8_t)
{
  sendPendingStatus();
  return USBD_OK;
}

static int8_t itfStartOfFrame() { return USBD_OK; }

static USBD_CDC_ItfTypeDef screenInterface = {
    itfInit,    itfDeInit,       itfControl,
    itfReceive, itfTransmitCplt, itfStartOfFrame,
};

static uint16_t clamp16(uint32_t us) { return us > 0xFFFF ? 0xFFFF : us; }

static int16_t linesToUs16(int32_t lines)
{
  if (lines > SCAN) lines = SCAN;
  if (lines < -SCAN) lines = -SCAN;
  return linesToUs(lines);
}

static void sendStatus(uint16_t seq, StatusCode code, uint32_t decodeUs = 0,
                       uint32_t waitUs = 0)
{
  taskENTER_CRITICAL();
  if (usbActive) {
    nextStatus.magic = STATUS_MAGIC;
    nextStatus.seq = seq;
    nextStatus.code = code;
    nextStatus.decodeUs = clamp16(decodeUs);
    nextStatus.waitUs = clamp16(waitUs);
    nextStatus.error = decodeError;
    nextStatus.copyUs = clamp16(copyUs);
    nextStatus.jpegUs = clamp16(jpegUs);
    nextStatus.convertUs = clamp16(convertUs);
    nextStatus.writeUs = clamp16(writeUs);
    nextStatus.dataUs = clamp16(dataUs);
    nextStatus.features = FEATURE_STREAMING | FEATURE_BEAM | FEATURE_CLOCK;
    nextStatus.underruns = underruns;
    nextStatus.beamUs = linesToUs16(beamLines);
    nextStatus.spareUs = racing ? linesToUs16(beamPlan.spare()) : SPARE_NONE;
    nextStatus.late = racing ? beamPlan.late() : 0;
    nextStatus.clocked = currentClock != 0;
    memset(nextStatus.reserved, 0, sizeof(nextStatus.reserved));
    statusPending = true;
    sendPendingStatus();
  }
  taskEXIT_CRITICAL();
}

// How much the USB interrupt has stored of the transfer that is still running
static uint32_t runningBytes()
{
  return hpcd_USB_OTG.OUT_ep[CDC_OUT_EP & 0x0F].xfer_count;
}

// The next frame to work on, which may still be arriving
static const Header* nextFrame()
{
  const Header* frame = nullptr;
  taskENTER_CRITICAL();
  if (frameGeneration != rx.generation()) {
    frameGeneration = rx.generation();
    frameHandled = false;
  }
  if (frameHandled && rx.front()) {
    frameHandled = false;
    if (rx.release() && usbActive) armReception();
  }
  if (!frameHandled) {
    frame = rx.front();
    if (!frame) frame = rx.incoming();
  }
  taskEXIT_CRITICAL();
  return frame;
}

// How many bytes of that frame are there
static uint32_t arrivedBytes()
{
  taskENTER_CRITICAL();
  uint32_t bytes = rx.arrived(runningBytes());
  taskEXIT_CRITICAL();
  return bytes;
}

// The rest of the frame will not come, or is not wanted any more
static bool frameAborted()
{
  return !usbActive || uiHold || frameGeneration != rx.generation();
}

static bool waitForData(uint32_t end)
{
  const uint32_t start = timersGetUsTick();
  uint32_t last = 0, since = start;
  bool ok = true;
  while (true) {
    const uint32_t bytes = arrivedBytes();
    if (bytes >= end) break;
    const uint32_t now = timersGetUsTick();
    if (bytes != last) {
      last = bytes;
      since = now;
    }
    if (frameAborted() || now - since > DATA_TIMEOUT_US) {
      ok = false;
      break;
    }
    vTaskDelay(1);
  }
  dataUs += timersGetUsTick() - start;
  return ok;
}

// ---------------------------------------------------------------------------
// The LCD's beam
// ---------------------------------------------------------------------------

// The line that is being shown. Less than 0, or SCREEN_H and more: in between two
// scans.
static int32_t beamLine()
{
  const int32_t above = ((LTDC->BPCR & LTDC_BPCR_AVBP) >> LTDC_BPCR_AVBP_Pos) + 1;
  return (int32_t)((LTDC->CPSR & LTDC_CPSR_CYPOS) >> LTDC_CPSR_CYPOS_Pos) - above;
}

static int32_t beamPosition()
{
  const int32_t line = beamLine();
  return beam.position(timersGetUsTick(), line);
}

// Notes when the LCD controller could not get pixels in time. The LCD driver has
// interrupts on for errors but does not handle them, so they are off meanwhile.
static uint32_t savedErrorInterrupts;

static void checkUnderrun()
{
  if (!(LTDC->ISR & (LTDC_ISR_FUIF | LTDC_ISR_TERRIF))) return;
  LTDC->ICR = LTDC_ICR_CFUIF | LTDC_ICR_CTERRIF;
  if (underruns < 255) underruns++;
}

static void watchUnderruns(bool on)
{
  constexpr uint32_t ERRORS = LTDC_IER_FUIE | LTDC_IER_TERRIE;
  // The LCD interrupt changes the same register
  taskENTER_CRITICAL();
  NVIC_DisableIRQ(LTDC_IRQn);
  __DSB();
  __ISB();
  if (on) {
    savedErrorInterrupts = LTDC->IER & ERRORS;
    LTDC->IER &= ~ERRORS;
  } else {
    LTDC->ICR = LTDC_ICR_CFUIF | LTDC_ICR_CTERRIF;
    LTDC->IER |= savedErrorInterrupts;
  }
  NVIC_EnableIRQ(LTDC_IRQn);
  taskEXIT_CRITICAL();
}

// ---------------------------------------------------------------------------
// The LCD's clock. Nothing else on this radio uses the PLL3.
// ---------------------------------------------------------------------------

struct Pll3 {
  uint32_t m, n, fraction;  // input / m * (n + fraction / 8192)
};

static bool pll3Restart(const Pll3& c)
{
  uint32_t start = timersGetUsTick();
  LL_RCC_PLL3_Disable();
  while (LL_RCC_PLL3_IsReady())
    if (timersGetUsTick() - start > 1000) return false;
  LL_RCC_PLL3FRACN_Disable();
  LL_RCC_PLL3_SetM(c.m);
  LL_RCC_PLL3_SetN(c.n);
  LL_RCC_PLL3_SetFRACN(c.fraction);
  if (c.fraction) LL_RCC_PLL3FRACN_Enable();
  LL_RCC_PLL3_Enable();
  start = timersGetUsTick();
  while (!LL_RCC_PLL3_IsReady())
    if (timersGetUsTick() - start > 2000) return false;
  return true;
}

static void setClock(uint32_t hz)
{
  // The normal setting multiplies 48 MHz by 4, which leaves no room for small
  // steps. The other one multiplies 48 / 14 MHz by a little more than 58, in
  // steps of 1 / 8192. Both are divided by 8 at the end.
  constexpr Pll3 NORMAL = {1, 4, 0};
  constexpr uint32_t M = 14, N = 58;
  constexpr auto times = [](uint32_t hz) {
    return (uint32_t)((uint64_t)hz * M * 8 * 8192 / 48000000);
  };
  static_assert(times(CLOCK_MIN) / 8192 == N && times(CLOCK_MAX) / 8192 == N,
                "only the fraction can be changed while it runs");
  if (hz && (hz < CLOCK_MIN || hz > CLOCK_MAX)) return;
  if (hz == currentClock) return;
  const Pll3 fine = {M, N, times(hz) % 8192};

  if (hz && currentClock) {
    // Small steps can be made while it runs
    LL_RCC_PLL3FRACN_Disable();
    delay_us(2);  // two periods of its input at least, says ST's HAL
    LL_RCC_PLL3_SetFRACN(fine.fraction);
    LL_RCC_PLL3FRACN_Enable();
  } else {
    // The LCD controller stands still for a moment. Nobody may use it then: the
    // UI task does not run now, and its interrupt has to wait.
    NVIC_DisableIRQ(LTDC_IRQn);
    __DSB();
    __ISB();
    if (!pll3Restart(hz ? fine : NORMAL)) {
      pll3Restart(NORMAL);
      hz = 0;
      wantedClock = 0;
    }
    NVIC_EnableIRQ(LTDC_IRQn);
  }
  currentClock = hz;
  lineNs = clockLineNs(hz ? hz : CLOCK_NORMAL);
}

// ---------------------------------------------------------------------------
// 2D accelerator
// ---------------------------------------------------------------------------

static bool dma2dWait()
{
  uint32_t start = timersGetUsTick();
  while (DMA2D->CR & DMA2D_CR_START) {
    if (timersGetUsTick() - start > DMA2D_TIMEOUT_US) {
      DMA2D->CR |= DMA2D_CR_ABORT;
      return false;
    }
  }
  return true;
}

static void dma2dStart(uint32_t mode, uint32_t inputFormat, const void* src,
                       uint32_t srcSkip, uint16_t* dst, uint32_t dstSkip,
                       uint32_t w, uint32_t h)
{
  DMA2D->IFCR = 0x3F;
  DMA2D->FGMAR = (uint32_t)src;
  DMA2D->FGOR = srcSkip;
  DMA2D->FGPFCCR = inputFormat;
  DMA2D->OPFCCR = LL_DMA2D_OUTPUT_MODE_RGB565;
  DMA2D->OMAR = (uint32_t)dst;
  DMA2D->OOR = dstSkip;
  DMA2D->NLR = (w << DMA2D_NLR_PL_Pos) | h;
  DMA2D->CR = mode;
  __DSB();
  DMA2D->CR = mode | DMA2D_CR_START;
}

static void convertStrip(const uint8_t* yuv, uint16_t* dst, uint32_t dstSkip,
                         uint32_t w)
{
  dma2dStart(LL_DMA2D_MODE_M2M_PFC,
             LL_DMA2D_INPUT_MODE_YCBCR | LL_DMA2D_CSS_420, yuv, 0, dst, dstSkip,
             w, MCU);
}

// ---------------------------------------------------------------------------
// JPEG decoder
// ---------------------------------------------------------------------------

#define JPEG_OUT MDMA_Channel0
#define JPEG_IN  MDMA_Channel1
#define PIXELS   MDMA_Channel2

// The decoder's FIFOs ask for a transfer when they are half full or half empty
constexpr uint32_t JPEG_FIFO_CHUNK = 32;

// The JPEG_CFR_* names in ST's device header are one bit off. The bits are at
// the same places as in SR, which is also how ST's HAL clears them.
constexpr uint32_t JPEG_CLEAR_FLAGS = JPEG_SR_EOCF | JPEG_SR_HPDF;

static void mdmaStop(MDMA_Channel_TypeDef* channel)
{
  channel->CCR &= ~MDMA_CCR_EN;
  uint32_t start = timersGetUsTick();
  while ((channel->CCR & MDMA_CCR_EN) && timersGetUsTick() - start < 1000)
    ;
}

static void mdmaStart(MDMA_Channel_TypeDef* channel, const volatile void* src,
                      volatile void* dst, uint32_t size)
{
  channel->CIFCR = MDMA_CIFCR_CTEIF | MDMA_CIFCR_CCTCIF | MDMA_CIFCR_CBRTIF |
                   MDMA_CIFCR_CBTIF | MDMA_CIFCR_CLTCIF;
  channel->CBNDTR = size;
  channel->CSAR = (uint32_t)src;
  channel->CDAR = (uint32_t)dst;
  __DSB();
  channel->CCR |= MDMA_CCR_EN;
}

static void jpegInit()
{
  __HAL_RCC_MDMA_CLK_ENABLE();
  __HAL_RCC_JPGDECEN_CLK_ENABLE();
  __DSB();
  mdmaStop(JPEG_OUT);
  mdmaStop(JPEG_IN);
  mdmaStop(PIXELS);

  __HAL_RCC_JPGDECRST_FORCE_RESET();
  __DSB();
  __HAL_RCC_JPGDECRST_RELEASE_RESET();
  __DSB();

  const uint32_t common = MDMA_SRC_DATASIZE_WORD | MDMA_DEST_DATASIZE_WORD |
                          MDMA_SOURCE_BURST_8BEATS | MDMA_DEST_BURST_8BEATS |
                          MDMA_DATAALIGN_PACKENABLE | MDMA_BUFFER_TRANSFER |
                          ((JPEG_FIFO_CHUNK - 1) << MDMA_CTCR_TLEN_Pos);

  JPEG_OUT->CCR = MDMA_PRIORITY_VERY_HIGH;
  JPEG_OUT->CTCR = common | MDMA_SRC_INC_DISABLE | MDMA_DEST_INC_WORD;
  JPEG_OUT->CTBR = MDMA_REQUEST_JPEG_OUTFIFO_TH;

  JPEG_IN->CCR = MDMA_PRIORITY_HIGH;
  JPEG_IN->CTCR = common | MDMA_SRC_INC_WORD | MDMA_DEST_INC_DISABLE;
  JPEG_IN->CTBR = MDMA_REQUEST_JPEG_INFIFO_TH;

  PIXELS->CCR = MDMA_PRIORITY_LOW;
  PIXELS->CTBR = 0;

  for (auto channel : {JPEG_OUT, JPEG_IN, PIXELS}) {
    channel->CBRUR = 0;
    channel->CLAR = 0;
    channel->CMAR = 0;
    channel->CMDR = 0;
  }

  // Same sequence as HAL_JPEG_Init()
  JPEG->CR = JPEG_CR_JCEN;
  JPEG->CONFR0 = 0;
  JPEG->CR |= JPEG_CR_IFF;
  JPEG->CR |= JPEG_CR_OFF;
  JPEG->CFR = JPEG_CLEAR_FLAGS;
  JPEG->CONFR1 |= JPEG_CONFR1_HDR;
}

// Copies 16 finished lines from fast RAM to the frame buffer
static void writeStrip(const uint16_t* src, uint16_t* dst, uint32_t w)
{
  const uint32_t lineBytes = w * 2;
  uint32_t config = MDMA_SRC_DATASIZE_DOUBLEWORD | MDMA_DEST_DATASIZE_DOUBLEWORD |
                    MDMA_SRC_INC_DOUBLEWORD | MDMA_DEST_INC_DOUBLEWORD |
                    MDMA_DATAALIGN_PACKENABLE | MDMA_FULL_TRANSFER |
                    MDMA_CTCR_SWRM | MDMA_CTCR_BWM;
  uint32_t blocks;

  if (w == SCREEN_W) {
    // One piece, in the longest bursts there are
    config |= MDMA_SOURCE_BURST_16BEATS | MDMA_DEST_BURST_16BEATS |
              ((128 - 1) << MDMA_CTCR_TLEN_Pos);
    blocks = lineBytes * MCU;
    PIXELS->CBRUR = 0;
  } else {
    // Line by line. Shorter bursts, as lines start at any multiple of 32 bytes
    // and a burst may not cross a 4 KB boundary.
    config |= MDMA_SOURCE_BURST_4BEATS | MDMA_DEST_BURST_4BEATS |
              ((32 - 1) << MDMA_CTCR_TLEN_Pos);
    blocks = lineBytes | ((MCU - 1) << MDMA_CBNDTR_BRC_Pos);
    PIXELS->CBRUR = ((SCREEN_W - w) * 2) << MDMA_CBRUR_DUV_Pos;
  }
  PIXELS->CTCR = config;
  mdmaStart(PIXELS, src, dst, blocks);
  PIXELS->CCR |= MDMA_CCR_SWRQ;
}

// Decoder, converter and copy work at the same time, each on its own strip.
// They hand over through two buffers each, so nobody waits for the slowest one
// more than needed. Rows are counted from the top.
static DecodeError jpegRun(const uint8_t* frame, uint32_t offset, const Rect& r,
                           uint16_t* dst)
{
  const uint32_t len = r.len, w = r.w, h = r.h;
  const uint8_t* data = frame + offset;
  const uint32_t tables = len < JPEG_TABLES ? len : JPEG_TABLES;
  if (!waitForData(offset + tables)) return DECODE_NO_DATA;
  if (!jpegUsable(data, tables, w, h)) return DECODE_UNSUPPORTED;

  const uint32_t yuvBytes = w / MCU * MCU_BYTES;
  const uint32_t rows = h / MCU;
  const uint32_t rowPixels = MCU * SCREEN_W;
  const WritePath path = writePath;

  uint32_t requested = 0, decoded = 0;  // decoder
  uint32_t converted = 0;               // converter
  uint32_t writing = 0, written = 0;    // copy
  enum { IDLE, CONVERT, WRITE } dma2dJob = IDLE;
  uint32_t dma2dSince = 0, writeSince = 0;
  uint32_t gateSince = 0;
  bool gated = false;  // the next strip has to wait for the beam

  // Same sequence as the HAL's JPEG_Init_Process()
  JPEG->CONFR1 |= JPEG_CONFR1_DE;
  JPEG->CONFR0 = 0;
  JPEG->CR |= JPEG_CR_IFF;
  JPEG->CR |= JPEG_CR_OFF;
  JPEG->CFR = JPEG_CLEAR_FLAGS;
  JPEG->CONFR0 = JPEG_CONFR0_START;

  uint32_t now = timersGetUsTick();
  uint32_t busySince = now, progress = now;
  Grace lastTransfer;

  // Gives the decoder what has arrived since the last time. Returns false when
  // it has all there is so far, and there is more to come.
  const uint32_t total = alignData(len);
  uint32_t fed = 0;
  auto feed = [&]() {
    if (fed == total) return true;
    if (fed && !(JPEG_IN->CISR & MDMA_CISR_CTCIF)) return true;  // busy
    uint32_t there = arrivedBytes();
    there = there > offset ? there - offset : 0;
    there = there >= total ? total : there & ~(JPEG_FIFO_CHUNK - 1);
    if (there <= fed) return false;
    // The USB interrupt wrote it through the cache
    SCB_CleanDCache_by_Addr((uint32_t*)(data + fed), there - fed);
    mdmaStart(JPEG_IN, data + fed, &JPEG->DIR, there - fed);
    fed = there;
    progress = now;
    return true;
  };

  while (written < rows) {
    now = timersGetUsTick();
    if (JPEG_IN->CISR & MDMA_CISR_TEIF) return DECODE_DMA_ERROR;

    if (!feed()) {
      if (frameAborted() || now - progress > DATA_TIMEOUT_US)
        return DECODE_NO_DATA;
      if (converted == decoded && written == converted &&
          total - fed > 1024) {
        // Nothing to do until more arrives: let the UI run
        vTaskDelay(1);
        const uint32_t slept = timersGetUsTick() - now;
        dataUs += slept;
        now += slept;
      }
    } else if (now - progress > DECODE_TIMEOUT_US) {
      return decoded < rows ? DECODE_TIMEOUT : DECODE_CONVERT_ERROR;
    }

    // Decoder
    if (requested > decoded) {
      const uint32_t sr = JPEG->SR;
      const uint32_t out = JPEG_OUT->CISR;
      if (out & MDMA_CISR_TEIF) return DECODE_DMA_ERROR;
      if (out & MDMA_CISR_CTCIF) {
        decoded++;
        progress = now;
        jpegUs += now - busySince;
        busySince = now;
      } else if ((sr & (JPEG_SR_EOCF | JPEG_SR_OFTF | JPEG_SR_OFNEF)) !=
                 JPEG_SR_EOCF) {
        lastTransfer.stop();  // still working
      } else if (lastTransfer.over(now, 100)) {
        return DECODE_BAD_SIZE;  // done, but the strip is not full
      }
    }
    if (requested == decoded && requested < rows && requested - converted < 2) {
      mdmaStart(JPEG_OUT, &JPEG->DOR, yuvStrips[requested & 1], yuvBytes);
      requested++;
      busySince = now;
      lastTransfer.stop();
    }

    // Converter, which may also have the job of copying
    if (dma2dJob != IDLE && !(DMA2D->CR & DMA2D_CR_START)) {
      if (DMA2D->ISR & (DMA2D_ISR_TEIF | DMA2D_ISR_CEIF))
        return DECODE_CONVERT_ERROR;
      if (dma2dJob == CONVERT) {
        converted++;
        progress = now;
        convertUs += now - dma2dSince;
        if (path == WRITE_DIRECT) writing = written = converted;
      } else {
        written++;
        writeUs += now - dma2dSince;
      }
      dma2dJob = IDLE;
    }

    // Copy
    if (path == WRITE_MDMA && writing > written) {
      const uint32_t flags = PIXELS->CISR;
      if (flags & MDMA_CISR_TEIF) return DECODE_DMA_ERROR;
      if (flags & MDMA_CISR_CTCIF) {
        if (racing) beamPlan.written(r.y + written * MCU, beamPosition());
        written++;
        progress = now;
        writeUs += now - writeSince;
      }
    }
    int32_t gate = 0;
    if (racing && writing == written && writing < converted) {
      gate = beamPlan.wait(r.y + writing * MCU, beamPosition());
      if (gate) {
        if (frameAborted()) return DECODE_NO_DATA;
        // With all buffers full there is nothing else to do: let the UI run
        if (gate > 90 && converted - written == 2 && decoded - converted == 2)
          vTaskDelay(1);
        if (!gated) gateSince = now;
        gated = true;
        progress = now = timersGetUsTick();
      } else if (gated) {
        gateUs += now - gateSince;
        gated = false;
      }
    }
    if (writing == written && writing < converted && !gate) {
      const uint16_t* rgb = rgbStrips[writing & 1];
      uint16_t* line = dst + writing * rowPixels;
      if (path == WRITE_MDMA) {
        writeStrip(rgb, line, w);
        writing++;
        writeSince = now;
      } else if (dma2dJob == IDLE) {
        dma2dStart(LL_DMA2D_MODE_M2M, LL_DMA2D_INPUT_MODE_RGB565, rgb, 0, line,
                   SCREEN_W - w, w, MCU);
        writing++;
        dma2dJob = WRITE;
        dma2dSince = now;
      }
    }

    if (dma2dJob == IDLE && converted < decoded && converted - written < 2) {
      const uint8_t* yuv = yuvStrips[converted & 1];
      if (path == WRITE_DIRECT)
        convertStrip(yuv, dst + converted * rowPixels, SCREEN_W - w, w);
      else
        convertStrip(yuv, rgbStrips[converted & 1], 0, w);
      dma2dJob = CONVERT;
      dma2dSince = now;
    }
  }

  // The end marker may still be missing
  while (!(JPEG->SR & JPEG_SR_EOCF)) {
    now = timersGetUsTick();
    if (JPEG->SR & JPEG_SR_OFNEF) return DECODE_BAD_SIZE;
    if (feed() ? now - progress > DECODE_TIMEOUT_US
               : frameAborted() || now - progress > DATA_TIMEOUT_US)
      return DECODE_TIMEOUT;
  }
  return DECODE_OK;
}

static DecodeError jpegDecode(const uint8_t* frame, uint32_t offset,
                              const Rect& r, uint16_t* dst)
{
  const DecodeError error = jpegRun(frame, offset, r, dst);
  JPEG->CONFR0 = 0;
  mdmaStop(JPEG_IN);  // may still hold back padding after the picture
  mdmaStop(JPEG_OUT);
  JPEG->CFR = JPEG_CLEAR_FLAGS;
  if (error == DECODE_OK) return error;

  mdmaStop(PIXELS);
  dma2dWait();
  jpegInit();  // do not let one bad frame affect the next
  return error;
}

// ---------------------------------------------------------------------------
// Display
// ---------------------------------------------------------------------------

static uint32_t savedFrameBuffer;
static unsigned shownBuffer;    // index in frameBuffers
static bool haveFullFrame;      // the shown buffer holds a complete picture
static bool replacedUi;         // the LCD shows one of our buffers
static uint64_t stale[MCU_ROWS];  // parts of the hidden buffer that are older

static uint32_t ticksMs() { return xTaskGetTickCount(); }

// Shows a buffer and waits until the LTDC has switched to it, so that the
// other one is free again.
static bool showBuffer(uint32_t address)
{
  LTDC_Layer1->CFBAR = address;
  LTDC->SRCR = LTDC_SRCR_VBR;
  uint32_t start = ticksMs();
  while (LTDC->SRCR & LTDC_SRCR_VBR) {
    if (ticksMs() - start > VBLANK_TIMEOUT_MS) return false;
    vTaskDelay(1);
  }
  return true;
}

static bool acquireDisplay()
{
  if (displayGranted && wantDisplay) return true;

  displayGranted = false;  // wait for the UI task to notice this request
  wantDisplay = true;
  uint32_t start = ticksMs();
  while (!displayGranted) {
    if (uiHold || ticksMs() - start > 1000) {
      wantDisplay = false;
      return false;
    }
    vTaskDelay(2);
  }
  // let a UI refresh that has just been started reach the LCD
  vTaskDelay(VBLANK_TIMEOUT_MS);

  watchUnderruns(true);
  setClock(wantedClock);
  savedFrameBuffer = LTDC_Layer1->CFBAR;
  dma2dWait();
  LL_DMA2D_DeInit(DMA2D);
  // Only the DMAs write to these buffers from now on
  SCB_CleanInvalidateDCache();
  jpegInit();
  shownBuffer = 0;
  haveFullFrame = false;
  replacedUi = false;
  return true;
}

static void releaseDisplay()
{
  if (!wantDisplay) return;
  dma2dWait();
  if (replacedUi) showBuffer(savedFrameBuffer);
  setClock(0);
  watchUnderruns(false);
  replacedUi = false;
  haveFullFrame = false;
  wantDisplay = false;
}

// Brings the hidden buffer up to date, except where the new frame draws anyway
static bool copyStale(const uint64_t* covered, const uint16_t* from,
                      uint16_t* to)
{
  bool ok = forEachMissing(
      stale, covered,
      [=](uint32_t col, uint32_t row, uint32_t cols, uint32_t rows) {
        uint32_t offset = (row * SCREEN_W + col) * MCU;
        uint32_t w = cols * MCU;
        if (!dma2dWait()) return false;
        dma2dStart(LL_DMA2D_MODE_M2M, LL_DMA2D_INPUT_MODE_RGB565,
                   from + offset, SCREEN_W - w, to + offset, SCREEN_W - w, w,
                   rows * MCU);
        return true;
      });
  return dma2dWait() && ok;
}

static void handleImage(const Header& h, const uint8_t* frame)
{
  decodeError = DECODE_OK;
  copyUs = jpegUs = convertUs = writeUs = dataUs = gateUs = 0;
  racing = false;
  beamLines = 0;
  underruns = 0;

  if (uiHold) {
    releaseDisplay();
    vTaskDelay(20);
    sendStatus(h.seq, STATUS_NEED_FULL);
    return;
  }

  if (userHidden) {
    releaseDisplay();
    vTaskDelay(20);
    sendStatus(h.seq, STATUS_HIDDEN);
    return;
  }

  if (h.rects == 0) {  // nothing changed on the computer
    sendStatus(h.seq, haveFullFrame ? STATUS_SHOWN : STATUS_NEED_FULL);
    return;
  }

  if (!waitForData(sizeof(Header) + h.rects * sizeof(Rect))) {
    decodeError = DECODE_NO_DATA;
    sendStatus(h.seq, STATUS_BAD_FRAME);
    return;
  }

  uint64_t covered[MCU_ROWS] = {};
  Rect r;
  const uint8_t* data;
  for (unsigned i = 0; i < h.rects; i++) {
    if (!frameRect(h, frame, i, r, data)) {
      sendStatus(h.seq, STATUS_BAD_FRAME);
      return;
    }
    for (uint32_t row = r.y / MCU; row < (r.y + r.h) / MCU; row++)
      covered[row] |= columnMask(r.x, r.w);
  }
  bool full = true;
  for (uint32_t row = 0; row < MCU_ROWS; row++)
    full = full && covered[row] == columnMask(0, SCREEN_W);

  if (!acquireDisplay()) {
    sendStatus(h.seq, STATUS_NEED_FULL);
    return;
  }
  if (!haveFullFrame && !full) {
    sendStatus(h.seq, STATUS_NEED_FULL);
    return;
  }

  uint32_t start = timersGetUsTick();
  // The first picture is drawn on the hidden page in any case
  racing = beamMode && haveFullFrame;
  unsigned page = racing ? shownBuffer : shownBuffer ^ 1;
  if (racing) {
    const int32_t line = beamLine();
    beam.start(start, line);
    const int32_t lead = beamLead(
        h.rects,
        [&](uint32_t i) {
          frameRect(h, frame, i, r, data);
          return r;
        },
        arrivedBytes(), blockNs, BYTE_NS);
    beamPlan.start(line, lead);
  }
  bool ok = racing || full || copyStale(covered, frameBuffers[shownBuffer],
                              frameBuffers[page]);
  copyUs = timersGetUsTick() - start;
  for (unsigned i = 0; ok && i < h.rects; i++) {
    ok = frameRect(h, frame, i, r, data);
    if (!ok) break;
    uint16_t* dst = frameBuffers[page] + r.y * SCREEN_W + r.x;
    const uint32_t offset = data - frame;
    DecodeError error = jpegDecode(frame, offset, r, dst);
    if (error != DECODE_OK) {
      decodeError = error;
      // Try again, with all of the data there
      if (error != DECODE_UNSUPPORTED && error != DECODE_NO_DATA &&
          waitForData(offset + alignData(r.len)))
        error = jpegDecode(frame, offset, r, dst);
    }
    ok = error == DECODE_OK;
  }
  uint32_t decoded = timersGetUsTick();
  checkUnderrun();

  if (!ok) {
    // This page is damaged: ask for a complete picture, which is then drawn on
    // the other one. Until then the last good picture stays, or with WRITE_BEAM
    // what there is of the new one.
    haveFullFrame = false;
    sendStatus(h.seq, STATUS_BAD_FRAME, decoded - start);
    return;
  }

  if (racing) {
    uint32_t blocks = 0;
    for (uint64_t row : covered) blocks += __builtin_popcountll(row);
    const uint32_t busy = decoded - start - gateUs - dataUs;
    if (blocks > 200) {
      uint32_t ns = busy * 1000 / blocks;
      if (ns < 5000) ns = 5000;
      if (ns > 14000) ns = 14000;
      blockNs += ((int32_t)ns - (int32_t)blockNs) / 8;
    }
    beamLines = beamPosition() - beamPlan.top();
    sendStatus(h.seq, STATUS_SHOWN, decoded - start, gateUs);
    return;
  }

  showBuffer((uint32_t)frameBuffers[page]);
  shownBuffer = page;
  replacedUi = true;
  haveFullFrame = true;
  // the buffer that is now hidden lacks what this frame drew
  memcpy(stale, covered, sizeof(stale));
  const int32_t line = beamLine();
  beamLines = line < (int32_t)SCREEN_H ? line : line - SCAN;
  sendStatus(h.seq, STATUS_SHOWN, decoded - start,
             timersGetUsTick() - decoded);
}

static void pcScreenTask()
{
  uint32_t lastFrame = 0;

  while (true) {
    ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(50));

    const Header* front;
    while (usbActive && (front = nextFrame()) != nullptr) {
      const Header h = *front;
      lastFrame = ticksMs();
      if (h.type == FRAME_HELLO) {
        userHidden = false;
        haveFullFrame = false;
        beamMode = h.rects == WRITE_BEAM;
        writePath = h.rects < WRITE_BEAM ? (WritePath)h.rects : WRITE_MDMA;
        racing = false;
        beamLines = 0;
        wantedClock = 0;
        if (wantDisplay && displayGranted) setClock(0);
        sendStatus(h.seq, STATUS_HELLO);
      } else if (h.type == FRAME_CLOCK) {
        LcdClock clock;
        if (h.size >= sizeof(clock) && waitForData(sizeof(Header) + sizeof(clock))) {
          memcpy(&clock, (const uint8_t*)front + sizeof(Header), sizeof(clock));
          wantedClock = clock.hz;
          if (wantDisplay && displayGranted) setClock(wantedClock);
        }
      } else {
        handleImage(h, (const uint8_t*)front);
      }
      frameHandled = true;
    }

    // Unplugged, or the computer stopped: give the LCD back to the UI
    if (wantDisplay &&
        (!usbActive || userHidden || uiHold ||
         ticksMs() - lastFrame > STREAM_TIMEOUT_MS))
      releaseDisplay();
  }
}

// ---------------------------------------------------------------------------
// Called by the UI task
// ---------------------------------------------------------------------------

void pcScreenUsbStart()
{
  static bool taskStarted = false;
  if (!taskStarted) {
    taskStarted = true;
    task_create(&pcScreenTaskId, pcScreenTask, "pcscreen", pcScreenStack,
                PC_SCREEN_STACK_SIZE, MENUS_TASK_PRIO + 1);
  }
  userHidden = false;
  rx.reset(rxMemory);
  usbActive = true;
  USBD_RegisterClass(&hUsbDevice, &pcScreenUsbClass);
  USBD_CDC_RegisterInterface(&hUsbDevice, &screenInterface);
}

void pcScreenUsbStop()
{
  // After this the task does not touch the USB hardware any more
  taskENTER_CRITICAL();
  usbActive = false;
  taskEXIT_CRITICAL();
}

bool pcScreenOwnsDisplay()
{
  bool granted = wantDisplay;
  displayGranted = granted;
  return granted;
}

void pcScreenHold(bool hold)
{
  uiHold = hold;
  if (!hold) return;
  for (int i = 0; wantDisplay && i < 250; i++) vTaskDelay(1);
}

void pcScreenHandleKeys()
{
  event_t event = getEvent();
  if (event == EVT_KEY_BREAK(KEY_EXIT)) userHidden = true;
  resetBacklightTimeout();
  inactivityTimerReset(ActivitySource::Keys);
}
