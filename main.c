/* USER CODE BEGIN Header */
/**
  ******************************************************************************
  * @file           : main.c
  * @brief          : Lab 8 (Lecture 9) - 8a baseline: node + gateway, no security
  *                   USART1 (PA9/PA10 = D8/D2)      -> ESP32-S3 board A (node)
  *                   USART6 (PC6/PC7 = CN10-4 / D9) -> ESP32-S3 board B (gateway)
  *                   USART2 (PA2/PA3)               -> console, ST-LINK VCP (COM9)
  *                   TIM2  : 1 us free-running 32-bit counter
  *                   DWT   : CPU cycle counter (for Lab 8c)
  ******************************************************************************
  */
/* USER CODE END Header */
/* Includes ------------------------------------------------------------------*/
#include "main.h"
#include "tim.h"
#include "usart.h"
#include "gpio.h"

/* Private includes ----------------------------------------------------------*/
/* USER CODE BEGIN Includes */
#include <stdio.h>
#include <string.h>
#include "app.h"
#include "mbedtls/aes.h"
/* USER CODE END Includes */

/* Private typedef -----------------------------------------------------------*/
/* USER CODE BEGIN PTD */

/* USER CODE END PTD */

/* Private define ------------------------------------------------------------*/
/* USER CODE BEGIN PD */

/* USER CODE END PD */

/* Private macro -------------------------------------------------------------*/
/* USER CODE BEGIN PM */

/* USER CODE END PM */

/* Private variables ---------------------------------------------------------*/

/* USER CODE BEGIN PV */
/* receive ring buffers: USART1 = board A, USART6 = board B, USART2 = console
   (rb_t and RB_SIZE are in app.h) */
rb_t rb1, rb6, rb2;
uint8_t rx1, rx6, rx2;   /* one-byte buffers for HAL_UART_Receive_IT */
/* USER CODE END PV */

/* Private function prototypes -----------------------------------------------*/
void SystemClock_Config(void);
/* USER CODE BEGIN PFP */

/* USER CODE END PFP */

/* Private user code ---------------------------------------------------------*/
/* USER CODE BEGIN 0 */

/* printf -> USART2 (syscalls.c calls __io_putchar for every character) */
int __io_putchar(int ch)
{
    uint8_t c = (uint8_t)ch;
    HAL_UART_Transmit(&huart2, &c, 1, HAL_MAX_DELAY);
    return ch;
}

static void rb_put(rb_t *r, uint8_t b)
{
    uint16_t n = (uint16_t)((r->h + 1) % RB_SIZE);
    if (n != r->t) {            /* if full, the byte is dropped */
        r->d[r->h] = b;
        r->h = n;
    }
}

int rb_get(rb_t *r, uint8_t *b)
{
    if (r->h == r->t) return 0; /* empty */
    *b = r->d[r->t];
    r->t = (uint16_t)((r->t + 1) % RB_SIZE);
    return 1;
}

/* called by HAL from the USARTx interrupt when one byte has arrived */
void HAL_UART_RxCpltCallback(UART_HandleTypeDef *h)
{
    if (h == &huart1) { rb_put(&rb1, rx1); HAL_UART_Receive_IT(&huart1, &rx1, 1); }
    if (h == &huart6) { rb_put(&rb6, rx6); HAL_UART_Receive_IT(&huart6, &rx6, 1); }
    if (h == &huart2) { rb_put(&rb2, rx2); HAL_UART_Receive_IT(&huart2, &rx2, 1); }
}

/* on an overrun etc. HAL stops receiving: restart it */
void HAL_UART_ErrorCallback(UART_HandleTypeDef *h)
{
    if (h == &huart1) HAL_UART_Receive_IT(&huart1, &rx1, 1);
    if (h == &huart6) HAL_UART_Receive_IT(&huart6, &rx6, 1);
    if (h == &huart2) HAL_UART_Receive_IT(&huart2, &rx2, 1);
}

/* microseconds since start-up (TIM2, prescaler 84-1, 32 bit) */
static inline uint32_t us_now(void)
{
    return __HAL_TIM_GET_COUNTER(&htim2);
}

/* ---- Lab 8c: AES-CMAC (RFC 4493), built on mbedtls AES-128-ECB ----
   The CubeMX mbedTLS pack has no cmac.c, so we implement CMAC ourselves
   on top of mbedtls_aes (aes.c is present). This aes_cmac() is reused by
   the command verifier. */
static void print_hex(const char *label, const uint8_t *d, int n)
{
    printf("%s", label);
    for (int i = 0; i < n; i++) printf("%02X", d[i]);
    printf("\r\n");
}

static void aes_ecb_enc(const uint8_t key[16], const uint8_t in[16], uint8_t out[16])
{
    mbedtls_aes_context a;
    mbedtls_aes_init(&a);
    mbedtls_aes_setkey_enc(&a, key, 128);
    mbedtls_aes_crypt_ecb(&a, MBEDTLS_AES_ENCRYPT, in, out);
    mbedtls_aes_free(&a);
}

static void cmac_shift_left(const uint8_t *in, uint8_t *out)
{
    uint8_t carry = 0;
    for (int i = 15; i >= 0; i--) {
        out[i] = (uint8_t)((in[i] << 1) | carry);
        carry = (in[i] & 0x80) ? 1 : 0;
    }
}

/* AES-CMAC of msg[0..len) with 16-byte key -> mac[16] */
void aes_cmac(const uint8_t key[16], const uint8_t *msg, size_t len, uint8_t mac[16])
{
    const uint8_t Rb = 0x87;
    uint8_t L[16], K1[16], K2[16], Z[16] = {0};

    aes_ecb_enc(key, Z, L);                       /* L = AES(key, 0^128) */
    cmac_shift_left(L, K1);
    if (L[0] & 0x80) K1[15] ^= Rb;
    cmac_shift_left(K1, K2);
    if (K1[0] & 0x80) K2[15] ^= Rb;

    size_t n = (len + 15) / 16;
    int complete;
    if (n == 0) { n = 1; complete = 0; }
    else complete = (len % 16 == 0);

    uint8_t M_last[16];
    size_t last = (n - 1) * 16;
    if (complete) {
        for (int i = 0; i < 16; i++) M_last[i] = msg[last + i] ^ K1[i];
    } else {
        size_t rem = len - last;
        for (size_t i = 0; i < 16; i++) {
            uint8_t b = (i < rem) ? msg[last + i] : (i == rem ? 0x80 : 0x00);
            M_last[i] = b ^ K2[i];
        }
    }

    uint8_t X[16] = {0}, Y[16];
    for (size_t i = 0; i < n - 1; i++) {
        for (int j = 0; j < 16; j++) Y[j] = X[j] ^ msg[i * 16 + j];
        aes_ecb_enc(key, Y, X);
    }
    for (int j = 0; j < 16; j++) Y[j] = M_last[j] ^ X[j];
    aes_ecb_enc(key, Y, mac);
}

static void cmac_test(void)
{
    const uint8_t key[16] = {
        0x2B,0x7E,0x15,0x16, 0x28,0xAE,0xD2,0xA6,
        0xAB,0xF7,0x15,0x88, 0x09,0xCF,0x4F,0x3C };
    uint8_t tag[16];

    aes_cmac(key, NULL, 0, tag);                  /* empty message */
    print_hex("CMAC(empty)   = ", tag, 16);
    printf("expected      = BB1D6929E95937287FA37D129B756746\r\n");
}

/* Lab 8c step 4: how long one command tag takes (median of 10, DWT cycles) */
static void cmac_cost(void)
{
    const uint8_t key[16] = {0};
    uint8_t msg[7] = {0x21,1,0,0,0,1,0}, tag[16];
    uint32_t best = 0xFFFFFFFF;
    for (int k = 0; k < 10; k++) {
        uint32_t c0 = DWT->CYCCNT;
        aes_cmac(key, msg, 7, tag);
        uint32_t dc = DWT->CYCCNT - c0;
        if (dc < best) best = dc;
    }
    /* Q = cycles / 84 MHz * 12.5 mA core current -> nC */
    uint32_t us_x100 = best * 100u / 84u;         /* microseconds x100 */
    printf("CMAC(7B) = %lu cycles = %lu.%02lu us @84MHz, Q ~ %lu nC\r\n",
           (unsigned long)best,
           (unsigned long)(us_x100 / 100), (unsigned long)(us_x100 % 100),
           (unsigned long)(best * 125u / 84u / 10u));   /* cycles/84e6 s *12.5mA in nC */
}

/* USER CODE END 0 */

/**
  * @brief  The application entry point.
  * @retval int
  */
int main(void)
{

  /* USER CODE BEGIN 1 */

  /* USER CODE END 1 */

  /* MCU Configuration--------------------------------------------------------*/

  /* Reset of all peripherals, Initializes the Flash interface and the Systick. */
  HAL_Init();

  /* USER CODE BEGIN Init */

  /* USER CODE END Init */

  /* Configure the system clock */
  SystemClock_Config();

  /* USER CODE BEGIN SysInit */

  /* USER CODE END SysInit */

  /* Initialize all configured peripherals */
  MX_GPIO_Init();
  MX_USART1_UART_Init();
  MX_USART2_UART_Init();
  MX_USART6_UART_Init();
  MX_TIM2_Init();
  /* USER CODE BEGIN 2 */
  setvbuf(stdout, NULL, _IONBF, 0);     /* print every character at once */

  HAL_TIM_Base_Start(&htim2);           /* 1 us counter */

  HAL_UART_Receive_IT(&huart1, &rx1, 1);
  HAL_UART_Receive_IT(&huart6, &rx6, 1);
  HAL_UART_Receive_IT(&huart2, &rx2, 1);

  /* DWT cycle counter, needed in Lab 8c to time the CMAC */
  CoreDebug->DEMCR |= CoreDebug_DEMCR_TRCENA_Msk;
  DWT->CYCCNT = 0;
  DWT->CTRL |= DWT_CTRL_CYCCNTENA_Msk;

  printf("\r\nLab 8 node boot. SystemCoreClock = %lu Hz\r\n", (unsigned long)SystemCoreClock);

  /* force the prescaler to load now and start counting from 0 */
  TIM2->EGR = TIM_EGR_UG;
  TIM2->CNT = 0;

  printf("PCLK1 = %lu Hz, TIM2 PSC = %lu, ARR = 0x%08lX\r\n",
         (unsigned long)HAL_RCC_GetPCLK1Freq(),
         (unsigned long)TIM2->PSC, (unsigned long)TIM2->ARR);

  for (int k = 0; k < 3; k++) {
      uint32_t t0 = us_now();
      uint32_t c0 = DWT->CYCCNT;
      while (DWT->CYCCNT - c0 < 84000000u) { }      /* exactly 84 M cycles = 1 s */
      printf("test %d: 84 M cycles = %lu us (TIM2)\r\n", k + 1,
             (unsigned long)(us_now() - t0));
  }
  cmac_test();      /* Lab 8c: verify the crypto before anything else */
  cmac_cost();      /* Lab 8c: cost of one command tag */
  app_init();
  /* USER CODE END 2 */

  /* Infinite loop */
  /* USER CODE BEGIN WHILE */
  while (1)
  {
    /* USER CODE END WHILE */

    /* USER CODE BEGIN 3 */
    app_poll();
  }
  /* USER CODE END 3 */
}

/**
  * @brief System Clock Configuration
  *        HSE 8 MHz (BYPASS, from ST-LINK) -> PLL /8 x336 /4 = 84 MHz
  * @retval None
  */
void SystemClock_Config(void)
{
  RCC_OscInitTypeDef RCC_OscInitStruct = {0};
  RCC_ClkInitTypeDef RCC_ClkInitStruct = {0};

  /** Configure the main internal regulator output voltage
  */
  __HAL_RCC_PWR_CLK_ENABLE();
  __HAL_PWR_VOLTAGESCALING_CONFIG(PWR_REGULATOR_VOLTAGE_SCALE2);

  /** Initializes the RCC Oscillators according to the specified parameters
  * in the RCC_OscInitTypeDef structure.
  */
  RCC_OscInitStruct.OscillatorType = RCC_OSCILLATORTYPE_HSE;
  RCC_OscInitStruct.HSEState = RCC_HSE_BYPASS;
  RCC_OscInitStruct.PLL.PLLState = RCC_PLL_ON;
  RCC_OscInitStruct.PLL.PLLSource = RCC_PLLSOURCE_HSE;
  RCC_OscInitStruct.PLL.PLLM = 8;
  RCC_OscInitStruct.PLL.PLLN = 336;
  RCC_OscInitStruct.PLL.PLLP = RCC_PLLP_DIV4;
  RCC_OscInitStruct.PLL.PLLQ = 7;
  if (HAL_RCC_OscConfig(&RCC_OscInitStruct) != HAL_OK)
  {
    Error_Handler();
  }

  /** Initializes the CPU, AHB and APB buses clocks
  */
  RCC_ClkInitStruct.ClockType = RCC_CLOCKTYPE_HCLK|RCC_CLOCKTYPE_SYSCLK
                              |RCC_CLOCKTYPE_PCLK1|RCC_CLOCKTYPE_PCLK2;
  RCC_ClkInitStruct.SYSCLKSource = RCC_SYSCLKSOURCE_PLLCLK;
  RCC_ClkInitStruct.AHBCLKDivider = RCC_SYSCLK_DIV1;
  RCC_ClkInitStruct.APB1CLKDivider = RCC_HCLK_DIV2;
  RCC_ClkInitStruct.APB2CLKDivider = RCC_HCLK_DIV1;

  if (HAL_RCC_ClockConfig(&RCC_ClkInitStruct, FLASH_LATENCY_2) != HAL_OK)
  {
    Error_Handler();
  }
}

/* USER CODE BEGIN 4 */

/* USER CODE END 4 */

/**
  * @brief  This function is executed in case of error occurrence.
  * @retval None
  */
void Error_Handler(void)
{
  /* USER CODE BEGIN Error_Handler_Debug */
  __disable_irq();
  while (1)
  {
  }
  /* USER CODE END Error_Handler_Debug */
}

#ifdef  USE_FULL_ASSERT
/**
  * @brief  Reports the name of the source file and the source line number
  *         where the assert_param error has occurred.
  * @param  file: pointer to the source file name
  * @param  line: assert_param error line source number
  * @retval None
  */
void assert_failed(uint8_t *file, uint32_t line)
{
  /* USER CODE BEGIN 6 */
  /* USER CODE END 6 */
}
#endif /* USE_FULL_ASSERT */
