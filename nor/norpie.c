/************************************************************************
  norflash.v - NOR flasher for PS3

Copyright (C) 2010-2011  Hector Martin "marcan" <hector@marcansoft.com>

This code is licensed to you under the terms of the GNU GPL, version 2;
see file COPYING or http://www.gnu.org/licenses/old-licenses/gpl-2.0.txt
*************************************************************************
 NORway.c (v0.8) - Teensy++ 2.0 port by judges@eEcho.com
*************************************************************************
 norpie.c (v0.1.0) - RP2350B (WeAct RP2350B core board) port by teec
*************************************************************************/

#include <assert.h>
#include "hardware/gpio.h"
#include "hardware/pwm.h"
#include "pico/bootrom.h"
#include "pico/time.h"
#include "pico/stdio.h"
#include "pico/stdio_usb.h"

/*
* Pinout information
* Address 0-22 on pins 0-22
* Data 0-15 on pins 32-47
* Control:
* - chip enable: 26
* - output enable: 27
* - reset: 28
* - write enable: 29
* - ready/busy: 30
* - tristate: 31
* LED on P25 (active high)
* P23 unused (push button to gnd on board)
* if edited then go and check all functions that configure gpio
*/
#define PIN_CHIP_EN   26
#define PIN_OUTPUT_EN 27
#define PIN_RESET     28
#define PIN_WRITE_EN  29
#define PIN_RDY_BSY   30
#define PIN_TRISTATE  31

// 23 pins starting at 0
#define ADDR_GPIO_SHIFT 0
#define ADDR_GPIO_END 22
const uint64_t ADDR_GPIO_MASK = 0x7fffff;
// 6 pins starting at 26
#define CONTROL_GPIO_SHIFT 26
#define CONTROL_GPIO_END 31
const uint64_t CONTROL_GPIO_MASK = 0x3f;
// 16 pins starting at 32
#define DATA_GPIO_SHIFT 32
#define DATA_GPIO_END 47
const uint64_t DATA_GPIO_MASK = 0xffff;

// Define state
#define S_IDLE      0
#define S_DELAY     1
#define S_ADDR2     2
#define S_ADDR3     3
#define S_READING   4
#define S_WDATA1    5
#define S_WDATA2    6
#define S_WRITING   7
#define S_WAITING   8
#define S_WRITEWORD   9
#define S_WRITEWORDUBM  10
#define S_WRITEWBP    11

// Define block/sector size for reading/writing
#define BSS_4     0x01000 //2Kwords = 4KB
#define BSS_8     0x02000 //4Kwords = 8KB
#define BSS_64    0x10000 //32Kwords = 64KB
#define BSS_128   0x20000 //64Kwords = 128KB
#define BSS_WORD  0x00002 //word = 2Bytes

#define set_data_as_input() gpio_set_dir_in_masked64(DATA_GPIO_MASK << DATA_GPIO_SHIFT)
#define set_data_as_output() gpio_set_dir_out_masked64(DATA_GPIO_MASK << DATA_GPIO_SHIFT)
#define read_data() (uint16_t)(gpio_get_all64() >> DATA_GPIO_SHIFT & DATA_GPIO_MASK)

void set_led_brightness(uint8_t duty) {
  pwm_set_gpio_level(PICO_DEFAULT_LED_PIN, (uint16_t)duty);
}

// reads bytes into provided buffer, returns true if timeout (specified in ms) occurred
bool getchar_until_timeout(uint8_t *buf, uintptr_t len, uint32_t maxtime) {
  absolute_time_t timeout = make_timeout_time_ms(maxtime);
  for (uintptr_t i = 0; i < len;) {
    int data = stdio_getchar();
    if (data >= 0) {
      buf[i++] = (uint8_t)(data);
    } else if (time_reached(timeout)) {
      return true;
    }
  }
  return false;
}

void usb_serial_flush_input() {
  while(stdio_getchar() >= 0) {}
}

// helper function that writes all the provided buffer to usb
void usb_serial_write(uint8_t *buf, uintptr_t len) {
  static_assert(sizeof(char) == sizeof(uint8_t), "gotta redo the usb stuff huh");
  stdio_put_string(buf, len, false, false);
}

// copied from rust cortex-m's asm::delay
// busy waits for a minimum number of cycles
void delay_cycles(uint32_t cycles) {
  uint32_t real_cycles = 1 + cycles / 2;
  asm volatile (
    "1:\n"
    "subs %0, #1\n"
    "bne 1b"
    : "+r" (real_cycles)
  );
}

// waits for minumum `nanos` ns, but actually probably at least 50% extra
void busy_wait_ns(uint16_t nanos) {
  uint32_t clocks = (uint32_t)(nanos) * SYS_CLK_MHZ / 1000;
  delay_cycles(clocks);
}

void put_address(uint32_t address) {
  gpio_put_masked(ADDR_GPIO_MASK << ADDR_GPIO_SHIFT, address << ADDR_GPIO_SHIFT);
};
void set_data_pins(uint16_t data) {
  gpio_put_masked64(DATA_GPIO_MASK << DATA_GPIO_SHIFT, (uint64_t)(data) << DATA_GPIO_SHIFT);
}
void put_data(uint16_t data) {
  set_data_pins(data);
  busy_wait_ns(100);
  gpio_put(PIN_WRITE_EN, false);
  // WE required hold time seems to be zero
  // wait anyway, wire to the flash might be long-ish
  busy_wait_ns(40);
  gpio_put(PIN_WRITE_EN, true);
}

uint32_t ADDR = 0;
void addr_increment(bool lock_address) {
  ADDR = (ADDR + 1) & ADDR_GPIO_MASK;
  if (!lock_address) return;

  put_address(ADDR);
}

// wait for max. 17 seconds for RY/BY high
bool state_waiting1(bool do_increment) {
  //wait 200ns for RY/BY to become active
  busy_wait_ns(200);
  
  //approx. 17secs
  absolute_time_t timeout = make_timeout_time_ms(17000);
  while (!time_reached(timeout)) {
    if (gpio_get(PIN_RDY_BSY)) {
      if (do_increment)
        addr_increment(true);
      return true;
    }
  } 
  return false;
}

// wait for RY/BY high while flashing the LED fast
uint8_t state_waiting2(bool do_increment) {
  busy_wait_ns(200);
  while (true) {
    if (gpio_get(PIN_RDY_BSY)) {
      if (do_increment)
        addr_increment(true);
      break;
    }
    set_led_brightness(255);
    sleep_ms(50);
    set_led_brightness(0);
    sleep_ms(50);
  }
  return S_IDLE;
}

// Reads control pins, returns bits in this order (lsb-first)
// 0: output enable
// 1: write enable
// 2: chip enable
// 3: ready/busy
// 4: reset
// 5: tristate
uint8_t state_byte() {
  return gpio_get(PIN_OUTPUT_EN)
    | gpio_get(PIN_WRITE_EN)  << 1
    | gpio_get(PIN_CHIP_EN)   << 2
    | gpio_get(PIN_RDY_BSY)   << 3
    | gpio_get(PIN_RESET)     << 4
    | gpio_get(PIN_TRISTATE)  << 5;
};

void bootloader() {
  // no pin high on activity, all interfaces enabled (as per a cold boot)
  rom_reset_usb_boot(0, 0);
};

// pure serial receive takes TODO secs for 16MB
void speedtest_receive() {
  uint8_t buf_write[BSS_4];

  if (getchar_until_timeout(buf_write, BSS_4, 500)) {
    //if receiving timeout, prepare to send FAIL!
    stdio_putchar_raw('R');
  } else {
    stdio_putchar_raw('K');
  };
}

// pure serial transmit takes TODO secs for 16MB
void speedtest_send() {
  uint8_t buf_read[64];
  for (uintptr_t idx = 0; idx < 64; ++idx)
    buf_read[idx] = idx;

  for (uintptr_t outer = 0; outer < BSS_128 / 64; ++outer) {
    usb_serial_write(buf_read, 64);
  }
}

// checks that the provided buffer (big endian) matches the flash's contents
//
// returns false on compare ok, true on fail
bool verify(const uint8_t *buffer, uint16_t len) {
  while (len > 0) {
    gpio_put(PIN_OUTPUT_EN, false);
    busy_wait_ns(100); //better safe than sorry

    uint16_t data = read_data();
    // big endian: high bits stored first in buffer
    if ((*buffer++ != (data >> 8 & 0xff)) || (*buffer++ != data & 0xff)) {
      gpio_put(PIN_OUTPUT_EN, true);
      return true;
    }

    gpio_put(PIN_OUTPUT_EN, true);
    addr_increment(true);
    len -= 2;
  }
  return false;
}

// sets up the input ports in the following way:
// - set data, address, all control (except ry/by) as out
// - pull tristate, chip_en low
// - pull write_en, out_en, reset high
// - set ry/by as pull-up input
void initports() {
  // drive tristate first to avoid southbridge damage
  gpio_put(PIN_TRISTATE, false); gpio_set_dir(PIN_TRISTATE, GPIO_OUT);
  gpio_put(PIN_CHIP_EN, false); gpio_set_dir(PIN_CHIP_EN, GPIO_OUT);

  gpio_put(PIN_OUTPUT_EN, true); gpio_set_dir(PIN_OUTPUT_EN, GPIO_OUT);
  gpio_put(PIN_WRITE_EN, true); gpio_set_dir(PIN_WRITE_EN, GPIO_OUT);
  gpio_put(PIN_RESET, true); gpio_set_dir(PIN_RESET, GPIO_OUT);

  gpio_pull_up(PIN_RDY_BSY);

  set_data_as_input();
  gpio_set_dir_out_masked(ADDR_GPIO_MASK << ADDR_GPIO_SHIFT);
};

// sets all ports as floating input
void releaseports() {
  gpio_disable_pulls(PIN_RDY_BSY);
  // set all as input
  gpio_set_dir_in_masked64(
    (ADDR_GPIO_MASK << ADDR_GPIO_SHIFT)
    | (CONTROL_GPIO_MASK << CONTROL_GPIO_SHIFT)
    | (DATA_GPIO_MASK << DATA_GPIO_SHIFT));
};

// assigns gpio to sio function, disables pulls, sets direction as input
// also initializes pwm on the led
void gpio_initial_setup() {
  // disable pulls for:
  // - address
  for (uint p = ADDR_GPIO_SHIFT; p <= ADDR_GPIO_END; ++p) { gpio_init(p); gpio_disable_pulls(p); }
  // - data
  for (uint p = DATA_GPIO_SHIFT; p <= DATA_GPIO_END; ++p) { gpio_init(p); gpio_disable_pulls(p); }
  // - control
  for (uint p = PIN_CHIP_EN; p <= PIN_TRISTATE; ++p) { gpio_init(p); gpio_disable_pulls(p); }
  releaseports();

  // LED setup
  gpio_set_function(PICO_DEFAULT_LED_PIN, GPIO_FUNC_PWM);
  const uint led_pwm_slice = pwm_gpio_to_slice_num(PICO_DEFAULT_LED_PIN);
  pwm_set_wrap(led_pwm_slice, 255);
  set_led_brightness(0);
  pwm_set_enabled(led_pwm_slice, true);
}

void flash_led(uint8_t count) {
  for (uint8_t i = 0; i < count; ++i) {
    set_led_brightness(255);
    sleep_ms(100);
    set_led_brightness(0);
    sleep_ms(100);
  }
}

// slow fade (~5s period) led until usb detected, then flash led and return
void fade_led() {
  for (int i=0; i<256; i+=5)
  {
    set_led_brightness(i);
    sleep_ms(20);

    if (stdio_usb_connected()) {
      //configure all i/o lines (and set tristate=low)
      initports();
      flash_led(5);
      return;
    }
  }

  for (int i=255; i>=0; i-=5)
  {
    set_led_brightness(i);
    sleep_ms(20);

    if (stdio_usb_connected()) {
      //configure all i/o lines (and set tristate=low)
      initports();
      flash_led(5);
      return;
    }
  }

  return;
}

// fast fade (~2.5s period) led until usb cmd received
int16_t fade_led_wait_for_cmd(void) {
  int16_t in_data;

  for (int i=0; i<256; i+=5)
  {
    set_led_brightness(i);
    sleep_ms(10);

    if ((in_data = stdio_getchar()) >= 0) {
      set_led_brightness(0);
      return in_data;
    }
  }

  for (int i=255; i>=0; i-=5)
  {
    set_led_brightness(i);
    sleep_ms(10);

    if ((in_data = stdio_getchar()) >= 0) {
      set_led_brightness(0);
      return in_data;
    }
  }
  
  return -1;
}

int main() {
  uint32_t bss = BSS_128;
  uint32_t vaddr;
  int16_t in_data;

  uint8_t wdata1;
  uint8_t state = S_IDLE;
  // at 60MHz
  uint8_t delay_ticks = 0;
  uint8_t tx_data = 0;
  uint8_t offset_2nddie = 0;
  uint8_t buf_ix = 0;
  uint8_t led_state = 0;

  bool tx_wr = false;
  bool do_increment = false;
  bool do_verify = false;

  uint8_t buf_read[64];
  uint8_t buf_write[BSS_4];

  gpio_initial_setup();

  stdio_usb_init();

  while (1) {
    // wait for the user to run client app
    // which sets DTR to indicate it is ready to receive.
    //while (!(usb_serial_get_control() & USB_SERIAL_RTS)) /* wait */ ;

    // discard anything that was received prior.  Sometimes the
    // operating system or other software will send a modem
    // "AT command", which can still be buffered.
    // don't actually discard because this eats the initial ping (TODO: DTR detect)
    // usb_serial_flush_input();

    while (!stdio_usb_connected()) {
      fade_led();
    }

    while (stdio_usb_connected()) { // is user still connected?
      tx_wr = false;
      switch (state) {
      case S_IDLE:
        if ((in_data = fade_led_wait_for_cmd()) != -1) {
          // command
          if (in_data == 0) {       //8'b00000000: NOP
          }
          else if (in_data == 1) {    //8'b00000001: READSTATE
            tx_data = state_byte();
            tx_wr = true;
          }
          else if (in_data == 2) {    //8'b00000010: PING1
            tx_data = 0x42;
            tx_wr = true;
          }
          else if (in_data == 3) {    //8'b00000011: PING2
            tx_data = 0xbd;
            tx_wr = true;
          }
          else if (in_data == 4) {    //8'b00000100: BOOTLOADER
            bootloader();
          }
          else if (in_data == 5) {    //8'b00000101: ADDR_INCR
            addr_increment(true);
          }
          else if ((in_data>>1)==3) {   //8'b0000011z: TRISTATE
            if (in_data & 1)
              initports();
              //CONT_PORT &= ~(1<<CONT_TRI); //LOW
            else
              releaseports();
              //CONT_PORT |= (1<<CONT_TRI); //HIGH
          }
          else if ((in_data>>1)==4) {   //8'b0000100z: RESET
            if (in_data & 1)
              gpio_put(PIN_RESET, false);
            else
              gpio_put(PIN_RESET, true);
          }
          /* else if ((in_data>>1)==6) {    //8'b0000110z: INIT/RELEASE PORTS
            if (in_data & 1)
              initports();
            else
              releaseports();
          } */
          /* else if (in_data == 12) {    //8'b00001101: SPEEDTEST_READ
            speedtest_send();
          }
          else if (in_data == 13) {   //8'b00001100: SPEEDTEST_WRITE
            speedtest_receive();
          } */
          else if ((in_data>>1)==6) {   //8'b0000110z: VERIFY
            do_verify = in_data & 1 != 0;
          }
          else if ((in_data>>1)==7) {   //8'b0000111z: WAIT
            do_increment = in_data & 1 != 0;
            state = S_WAITING;
          }
          else if ((in_data>>3)==2) {   //8'b00010zzz: READ
            switch (in_data & 0x7) {
              case 0: bss = BSS_4; break;
              case 1: bss = BSS_8; break;
              case 2: bss = BSS_64; break;
              case 3: bss = BSS_128; break;
              default: bss = BSS_WORD; break;
            }

            state = S_READING;
          }
          else if ((in_data>>1)==12) {  //8'b0001100z: WRITE
            gpio_put(PIN_OUTPUT_EN, true);
            gpio_put(PIN_WRITE_EN, false);
            gpio_put(PIN_CHIP_EN, false);
            do_increment = in_data & 1 != 0;
            state = S_WDATA1;
          }
          else if ((in_data>>1)==0x0D) {  //8'b0001101z: WRITEWORD
            gpio_put(PIN_OUTPUT_EN, true);
            gpio_put(PIN_CHIP_EN, false);
            offset_2nddie = (in_data & 1) ? 0x40 : 0; //A22=HIGH for Samsung K8Q2815
            do_increment = false;
            state = S_WRITEWORD;
          }
          else if ((in_data>>1)==0x0E) {  //8'b0001110z: WRITEWORDUBM
            gpio_put(PIN_OUTPUT_EN, true);
            gpio_put(PIN_CHIP_EN, false);
            offset_2nddie = (in_data & 1) ? 0x40 : 0; //A22=HIGH for Samsung K8Q2815
            do_increment = false;
            state = S_WRITEWORDUBM;
          }
          else if ((in_data>>1)==0x0F) {  //8'b0001111z: WRITEWBP
            gpio_put(PIN_OUTPUT_EN, true);
            gpio_put(PIN_CHIP_EN, false);
            offset_2nddie = 0;
            do_increment = false;
            state = S_WRITEWBP;
          }
          else if ((in_data>>6)==1) {   //8'b01zzzzzz: DELAY
            delay_ticks = in_data & 0x3F;
            state = S_DELAY;
          }
          else if ((in_data>>7)==1) {   //8'b1zzzzzzz: ADDR
            //CONT_PORT |= (1<<CONT_CE); //HIGH
            // ADDR is sent highest byte first
            ADDR = (in_data & 0x7F) << 16 | (ADDR & 0x00FFFF);
            state = S_ADDR2;
          }
        }
        break;

      // delay is expressed as 60MHz clocks
      // so ~16.7ns per clock
      case S_DELAY: 
        sleep_us(delay_ticks / 60);
        busy_wait_ns(17 * (delay_ticks % 60));
        state = S_IDLE;
        break;

      case S_ADDR2:
        if ((in_data = stdio_getchar()) >= 0) {
          ADDR = ADDR & 0xFF00FF | (uint32_t)(in_data << 8);
          state = S_ADDR3;
        }
        break;

      // ADDR3 is actually the first address byte
      case S_ADDR3:
        if ((in_data = stdio_getchar()) >= 0) {
          ADDR = ADDR & 0xFFFF00 | (uint32_t)in_data;
          put_address(ADDR);
          //CONT_PORT &= ~(1<<CONT_CE); //LOW
          state = S_IDLE;
        }
        break;

      case S_READING:
        led_state ^= 0xFF;
        set_led_brightness(led_state);
        
        if (bss == BSS_WORD) {
          gpio_put(PIN_OUTPUT_EN, false);
          busy_wait_ns(100); //better safe than sorry
          uint16_t data = read_data();
          stdio_putchar_raw((uint8_t)(data >> 8 & 0xFF));
          stdio_putchar_raw((uint8_t)(data & 0xFF));
          gpio_put(PIN_OUTPUT_EN, true);
        } else {
          uintptr_t addr, buf_ix;
          for (addr = buf_ix = 0; addr != bss / 2; ++addr) {
            gpio_put(PIN_OUTPUT_EN, false);
            busy_wait_ns(100); //better safe than sorry
            uint16_t data = read_data();
            buf_read[buf_ix++] = (uint8_t)(data >> 8 & 0xFF);
            buf_read[buf_ix++] = (uint8_t)(data & 0xFF);
            gpio_put(PIN_OUTPUT_EN, true);
            addr_increment(true);
            if (buf_ix == 64) {
              usb_serial_write(buf_read, buf_ix);
              buf_ix = 0;
            }
          }
        }
        
        state = S_IDLE;
        break;

      case S_WDATA1:
        if ((in_data = stdio_getchar()) >= 0) {
          wdata1 = (uint8_t)in_data;
          state = S_WDATA2;
        }
        break;

      case S_WDATA2:
        if ((in_data = stdio_getchar()) >= 0) {
          uint16_t to_write = (uint16_t)(wdata1) << 8 | in_data;
          set_data_as_output();
          gpio_put(PIN_WRITE_EN, false);
          set_data_pins(to_write);
          busy_wait_ns(100);
          state = S_WRITING;
        }
        break;

      case S_WRITING:
        gpio_put(PIN_WRITE_EN, true);
        if (do_increment)
          addr_increment(true);
        state = S_IDLE;
        busy_wait_ns(100);
        set_data_as_input();
        break;

      case S_WRITEWORD: //"single word program mode"
        state = S_IDLE;

        led_state ^= 255;
        set_led_brightness(led_state);

        if (getchar_until_timeout(buf_write, BSS_4, 1000)) {
          //if receiving timeout, prepare to send FAIL!
          tx_data = 'R';
          tx_wr = true;
          //and exit case
          break;
        }

        vaddr = ADDR;

        set_data_as_output();
        uintptr_t i = 0;
        for (; i < BSS_4; i += 2) {
          if ((buf_write[i] == 0xFF) && (buf_write[i+1] == 0xFF)) {
            addr_increment(false);
            continue;
          }

          put_address(offset_2nddie << 16 | 0x555); put_data(0xAA);
          put_address(offset_2nddie << 16 | 0x2AA); put_data(0x55);
          put_address(offset_2nddie << 16 | 0x555); put_data(0xA0);
          put_address(ADDR);
          put_data((uint16_t)(buf_write[i]) << 8 | (uint16_t)(buf_write[i+1]));

          addr_increment(false);
          if (!state_waiting1(false))
            break;
        }
        set_data_as_input();
        if (i < BSS_4) {  //if ack timeout, prepare to send FAIL!
          tx_data = 'T';
          tx_wr = true;
          break; //and exit case
        }

        if (do_verify) {
          ADDR = vaddr;
          put_address(vaddr);
          
          if (verify(buf_write, BSS_4) == 1) {
            tx_data = 'V';
            tx_wr = true;
          }
        } else {
          tx_data = 'K';    //ALL OK! prepare OK response
          tx_wr = true;
        }
        break;

      case S_WRITEWORDUBM: //"single word unlock bypass mode"
        state = S_IDLE;

        led_state ^= 255;
        set_led_brightness(led_state);

        if (getchar_until_timeout(buf_write, BSS_4, 1000)) {
          tx_data = 'R'; //if receiving timeout, prepare to send FAIL!
          tx_wr = true;
          break;      //and exit case
        }

        vaddr = ADDR;

        set_data_as_output();
        // enter unlock bypass mode
        put_address(offset_2nddie << 16 | 0x555); put_data(0xAA);
        put_address(offset_2nddie << 16 | 0x2AA); put_data(0x55);
        put_address(offset_2nddie << 16 | 0x555); put_data(0x20);
        put_address(ADDR);

        for (i = 0; i < BSS_4; i += 2) {
          if ((buf_write[i] == 0xFF) && (buf_write[i+1] == 0xFF)) {
            addr_increment(1);
            continue;
          }

          put_data(0xA0);
          put_data((uint16_t)(buf_write[i] << 8) | (uint16_t)(buf_write[i+1]));

          //wait for RY/BY and increment address
          if (!state_waiting1(1))
            break;
        }   

        //exit unlock bypass mode
        put_data(0x90);
        put_data(0x0);
        set_data_as_input();

        if (i < BSS_4) {  //if ack timeout, prepare to send FAIL!
          tx_data = 'T';
          tx_wr = true;
          break;      //and exit case
        }

        if (do_verify == 1) {
          ADDR = vaddr;
          put_address(vaddr);
          
          if (verify(buf_write, BSS_4)) {
            tx_data = 'V';
            tx_wr = true;
            break;      //and exit case
          }
        }

        tx_data = 'K';    //ALL OK! prepare OK response
        tx_wr = true;
        break;

      case S_WRITEWBP: //"write buffer programming"
        state = S_IDLE;

        led_state ^= 255;
        set_led_brightness(led_state);
        
        if (getchar_until_timeout(buf_write, BSS_4, 1000)) {
          //if receiving timeout, prepare to send FAIL!
          tx_data = 'R';
          tx_wr = true;
          break;      //and exit case
        }
        
        uint32_t saddr = ADDR;
        uint8_t k;
        vaddr = ADDR;
        
        set_data_as_output();
        for (i = 0; i < BSS_4; i += 64) {
          saddr = ADDR;
          
          // enter write buffer programming mode
          put_address(0x555); put_data(0xAA);
          put_address(0x2AA); put_data(0x55);
          put_address(saddr); put_data(0x25);
          put_address(saddr); put_data(0x1F);

          for (uintptr_t k = 0; k < 64; k += 2) {
            put_data((uint16_t)(buf_write[i+k]) << 8 | (uint16_t)(buf_write[i+k+1]));
            addr_increment(1);
          }

          put_address(saddr); put_data(0x29);

          //wait for RY/BY
          if (!state_waiting1(0))
            break;
        }
        set_data_as_input();

        if (i < BSS_4) {  //if ack timeout, prepare to send FAIL!
          tx_data = 'T';
          tx_wr = true;
          break;      //and exit case
        }
        
        if (do_verify == 1) {
          ADDR = vaddr;
          put_address(vaddr);
          
          if (verify(buf_write, BSS_4)) {
            tx_data = 'V';
            tx_wr = true;
            break;      //and exit case
          }
        }

        tx_data = 'K';    //ALL OK! prepare OK response
        tx_wr = true;
        break;

      case S_WAITING:
        state = state_waiting2(do_increment);
        break;

      default:
        break;
      }
        
      if (tx_wr) {
        stdio_putchar_raw(tx_data);
      }

      set_led_brightness(0);
    }   
  }
}
