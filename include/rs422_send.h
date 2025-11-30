/* rs422_send.h */
#ifndef RS422_SEND_H
#define RS422_SEND_H

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <termios.h>
#include <time.h>

#define RS422_DEVICE "/dev/ttyS8"
/*
 * echo 138 > /sys/class/gpio/export
 * echo out > /sys/class/gpio/gpio138/direction
 * echo 39 > /sys/class/gpio/export
 * echo out > /sys/class/gpio/gpio39/direction
 * stty -F /dev/ttyS8 ispeed 115200 ospeed 115200 cs8
 * echo 1 > /sys/class/gpio/gpio39/value
 * echo 0 > /sys/class/gpio/gpio138/value
 * echo tronlong > /dev/ttyS8
 */
#pragma pack(push, 1)
typedef struct {
    uint8_t header_high;
    uint8_t header_low;
    uint8_t valid_flags;
    uint8_t horizontal_offset_1;
    uint8_t horizontal_offset_2;
    uint8_t horizontal_offset_3;
    uint8_t horizontal_offset_4;
    uint8_t vertical_offset_1;
    uint8_t vertical_offset_2;
    uint8_t vertical_offset_3;
    uint8_t vertical_offset_4;
    uint8_t reserved;
    uint8_t frame_count;
    uint8_t checksum;
    uint8_t tail_high;
    uint8_t tail_low;
} Frame;
#pragma pack(pop)

uint8_t calculate_checksum(const Frame* frame);
Frame assign_frame_thread(uint8_t valid_flages,float A_value, float B_value);
int Send_Frame(Frame frame, int fd);

uint8_t calculate_checksum(const Frame* frame) {
    uint8_t checksum = 0;
    checksum += frame->valid_flags;
    checksum += frame->horizontal_offset_1;
    checksum += frame->horizontal_offset_2;
    checksum += frame->horizontal_offset_3;
    checksum += frame->horizontal_offset_4;
    checksum += frame->vertical_offset_1;
    checksum += frame->vertical_offset_2;
    checksum += frame->vertical_offset_3;
    checksum += frame->vertical_offset_4;
    checksum += frame->reserved;
    return checksum;
}

Frame assign_frame_thread(uint8_t valid_flages,float A_value, float B_value) {
    Frame frame;
    uint8_t* A_bytes = (uint8_t*)&A_value;
    uint8_t* B_bytes = (uint8_t*)&B_value;

    frame.header_high = 0x55;
    frame.header_low = 0xAA;
    frame.valid_flags = valid_flages;
    frame.horizontal_offset_1 = A_bytes[0];
    frame.horizontal_offset_2 = A_bytes[1];
    frame.horizontal_offset_3 = A_bytes[2];
    frame.horizontal_offset_4 = A_bytes[3];
    frame.vertical_offset_1 = B_bytes[0];
    frame.vertical_offset_2 = B_bytes[1];
    frame.vertical_offset_3 = B_bytes[2];
    frame.vertical_offset_4 = B_bytes[3];
    frame.reserved = 0x00;
    frame.frame_count = 0x00;
    frame.tail_high = 0x0D;
    frame.tail_low = 0x0A;
    frame.checksum = calculate_checksum(&frame);

    return frame;
}

int Send_Frame(Frame frame, int fd) {
    ssize_t bytes_sent;
    const char *data = (const char*)&frame;
    bytes_sent = write(fd, data, sizeof(Frame));
    if (bytes_sent < 0) {
        perror("Failed to send data over RS-422");
        return 0;
    }
    return 1;
}

int check_gpio(int gpio) {
    char path[128];
    snprintf(path, sizeof(path), "/sys/class/gpio/gpio%d/value", gpio);
    FILE *file = fopen(path, "r");
    if (file) {
        fclose(file);
        return 1;
    }
    return 0;
}

void init_gpio_and_uart() {
    int ret;
    if (!check_gpio(138)) {
        ret = system("echo 138 > /sys/class/gpio/export");
        if (ret != 0) {
            fprintf(stderr, "Error: Failed to export GPIO 138.\n");
        }
        ret = system("echo out > /sys/class/gpio/gpio138/direction");
        if (ret != 0) {
            fprintf(stderr, "Error: Failed to set GPIO 138 direction.\n");
        }
    }
    if (!check_gpio(39)) {
        ret = system("echo 39 > /sys/class/gpio/export");
        if (ret != 0) {
            fprintf(stderr, "Error: Failed to export GPIO 39.\n");
        }
        ret = system("echo out > /sys/class/gpio/gpio39/direction");
        if (ret != 0) {
            fprintf(stderr, "Error: Failed to set GPIO 39 direction.\n");
        }
    }
    ret = system("echo 1 > /sys/class/gpio/gpio39/value");
    if (ret != 0) {
        fprintf(stderr, "Error: Failed to set GPIO 39 value.\n");
    }
    ret = system("echo 0 > /sys/class/gpio/gpio138/value");
    if (ret != 0) {
        fprintf(stderr, "Error: Failed to set GPIO 138 value.\n");
    }
    ret = system("stty -F /dev/ttyS8 ispeed 115200 ospeed 115200 cs8");
    if (ret != 0) {
        fprintf(stderr, "Error: Failed to configure /dev/ttyS8.\n");
    }
}

#endif /* RS422_SEND_H */