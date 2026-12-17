/*
 * @Author: ischen.x ischen.x@foxmail.com
 * @Date: 2026-04-17 10:21:07
 * @LastEditors: ischen.x ischen.x@foxmail.com
 * @LastEditTime: 2026-12-17 14:36:04
 * 
 * Copyright (c) 2026 by fhchengz, All Rights Reserved. 
 */
#include "fh_bootloader.h"
#include "fh_stream.h"
#include <string.h>
#include <time.h>
#include "fh_sw_crc.h"
#include "ringbuff.h"
#include "usart.h"
#include "main.h"

#define FH_BL_UART huart1

#define FH_BL_PRINT printf

int fh_bl_packet_send(uint8_t *data, uint16_t len)
{
    return HAL_UART_Transmit(&FH_BL_UART, data, len, 100);
}

static fh_bl_upgrade_check_cb_t upgrade_check_cb = NULL; // 用户自定义升级检测回调
static fh_bl_upgrade_exec_cb_t  upgrade_exec_cb  = NULL; // 用户自定义升级执行回调

void fh_bl_register_upgrade(fh_bl_upgrade_check_cb_t check_cb, fh_bl_upgrade_exec_cb_t exec_cb)
{
    upgrade_check_cb = check_cb;
    upgrade_exec_cb = exec_cb;
}

int fh_bl_info_write(fh_bl_info_t *info)
{
    uint32_t original_crc = info->info_crc; // 保存原始CRC值
    info->magic = FH_BL_INFO_MAGIC; // 设置magic
    info->info_crc = 0; // 先把CRC字段清零，计算CRC时不包含CRC字段本身
    info->info_crc = fh_sw_crc32((uint8_t *)info, sizeof(fh_bl_info_t)); // 计算info区数据的CRC
    if (info->info_crc != original_crc) { // 如果CRC不一致，说明info区数据被修改过，需要写入flash
        HAL_FLASH_Unlock(); // 解锁FLASH
        // 先擦除info区所在的扇区，再写入数据
        FLASH_EraseInitTypeDef FlashEraseInit;
        HAL_StatusTypeDef FlashStatus = HAL_OK;
        uint32_t SectorError = 0;
        FlashEraseInit.TypeErase = FLASH_TYPEERASE_SECTORS;     //擦除类型，扇区擦除
        FlashEraseInit.Sector = FH_BL_INFO_SECTOR; //要擦除的扇区
        FlashEraseInit.NbSectors = 1;                           //一次只擦除一个扇区
        FlashEraseInit.VoltageRange = FLASH_VOLTAGE_RANGE_3;    //电压范围，VCC=2.7~3.6V之间!!
        if (HAL_FLASHEx_Erase(&FlashEraseInit, &SectorError) != HAL_OK)
        {
            return -1; //发生错误了
        }

        FlashStatus = FLASH_WaitForLastOperation(20000); //等待上次操作完成
        if (FlashStatus != HAL_OK)
        {
            return -1; //发生错误了
        }
        for (uint16_t i = 0; i < sizeof(fh_bl_info_t); i += 4) {
            uint32_t word = *(uint32_t *)((uint8_t *)info + i); // 取4字节数据
            if (HAL_FLASH_Program(FLASH_TYPEPROGRAM_WORD, FH_BL_INFO_ADDR + i, word) != HAL_OK) {
                HAL_FLASH_Lock(); // 上锁FLASH
                return -1; // 写入失败
            }
        }
        HAL_FLASH_Lock(); // 上锁FLASH
    }
    return 0; // 写入成功
}

/**
 * @brief 读取info区数据到info结构体，校验CRC，如果无效则清零info结构体并设置升级标志
 * 
 * @param info 
 * @return int info有效返回0，info无效返回-1
 */
int fh_bl_info_read(fh_bl_info_t *info)
{
    int ret = 0;
    memcpy(info, (void *)FH_BL_INFO_ADDR, sizeof(fh_bl_info_t));
    uint32_t original_crc = info->info_crc; // 保存原始CRC值
    info->info_crc = 0; // 先把CRC字段清零，计算CRC时不包含CRC字段本身
    if ((fh_sw_crc32((uint8_t *)info, sizeof(fh_bl_info_t)) != original_crc) || (info->magic != FH_BL_INFO_MAGIC)) { // CRC校验失败或magic不正确，说明info区数据无效
        FH_BL_PRINT("bootloader info crc check failed\r\n");
        memset(info, 0x00, sizeof(fh_bl_info_t)); // 无效信息，全0xFF表示
        info->magic = FH_BL_INFO_MAGIC; // 设置magic，表示info区已初始化
        info->upgrade_flag = 1; // 需要升级
        ret = -1;
    }
    return ret; // 返回0表示info有效，-1表示info无效
}

int fh_bl_clear_app(void)
{
    FLASH_EraseInitTypeDef FlashEraseInit;
    HAL_StatusTypeDef FlashStatus = HAL_OK;
    uint32_t SectorError = 0;
    HAL_FLASH_Unlock();            //解锁
    FlashEraseInit.TypeErase = FLASH_TYPEERASE_SECTORS;     //擦除类型，扇区擦除
    FlashEraseInit.Sector = FH_BL_APP_SECTOR; //要擦除的扇区
    FlashEraseInit.NbSectors = FH_BL_APP_SECTOR_NUM;                           //一次只擦除一个扇区
    FlashEraseInit.VoltageRange = FLASH_VOLTAGE_RANGE_3;    //电压范围，VCC=2.7~3.6V之间!!
    if (HAL_FLASHEx_Erase(&FlashEraseInit, &SectorError) != HAL_OK)
    {
        return -1; //发生错误了
    }

    FlashStatus = FLASH_WaitForLastOperation(20000); //等待上次操作完成
    if (FlashStatus != HAL_OK)
    {
        return -1; //发生错误了
    }
    HAL_FLASH_Lock();              //上锁
    return 0;
}

//需要4字节对齐写入flash
int stm32_flash_write(uint32_t addr, uint8_t *data, uint16_t len)
{
    HAL_FLASH_Unlock(); // 解锁FLASH
    for (uint16_t i = 0; i < len; i += 4) {
        uint32_t word = *(uint32_t *)(data + i); // 取4字节数据
        if (HAL_FLASH_Program(FLASH_TYPEPROGRAM_WORD, addr + i, word) != HAL_OK) {
            HAL_FLASH_Lock(); // 上锁FLASH
            return -1; // 写入失败
        }
    }
    HAL_FLASH_Lock(); // 上锁FLASH
    return 0; // 写入成功
}

static uint8_t write_buff[4096] = {0}; // 写入缓冲区
static uint16_t write_ptr = 0;          // 写入缓冲区指针 写入缓冲区已有的数据长度
static uint32_t flash_write_ptr = FH_BL_APP_ADDR; // FLASH写入指针，初始为APP地址
int fh_bl_firmware_write(uint8_t *data, uint16_t len)
{
    memcpy(write_buff + write_ptr, data, len); // 
    write_ptr += len;
    if (write_ptr >= 3072) { // 接收到大于3072字节的数据，写入flash
        // 取4字节的整数倍长度写入flash，并更新写入指针和缓冲区指针
        uint16_t write_len = (write_ptr / 4) * 4; // 取4字节的整数倍长度，舍去不足4字节的部分，留在缓冲区里等待下次写入时补齐到4字节再写入flash
        if (stm32_flash_write(flash_write_ptr, write_buff, write_len) != 0) {
            return -1; // 写入flash失败
        }
        // 把剩下没写入的数据移到缓冲区开头
        flash_write_ptr += write_len; // 更新flash写入指针
        memmove(write_buff, write_buff + write_len, write_ptr - write_len); // 把剩下的数据移到缓冲区开头
        write_ptr -= write_len; // 更新缓冲区指针
    }
    return 0;
}

// 写入最后剩下的数据到flash，并计算APP大小
int fh_bl_firmware_finish(size_t *app_size)
{
    int16_t write_len = 0; 
    if (write_ptr > 0) { // 如果缓冲区还有剩余数据，写入flash
        write_len = (write_ptr / 4) * 4 + 4; // 取4字节的整数倍长度，如果不足4字节，补齐到4字节
        if (stm32_flash_write(flash_write_ptr, write_buff, write_len) != 0) {
            return -1; // 写入flash失败
        }
    } 
    *app_size = flash_write_ptr + write_ptr - FH_BL_APP_ADDR; // 计算APP大小
    flash_write_ptr += write_len; // 更新flash写入指针
    flash_write_ptr = FH_BL_APP_ADDR;   //重置FLASH写入指针
    write_ptr = 0;                      //重置写入缓冲区指针
    return 0;
}

/*****************************************fh_bootloader 内部函数*********************************************** */
typedef struct {
    uint32_t pack_id; // 数据包ID，4字节
    uint8_t data[];   // 数据内容，长度不固定
} fh_bl_firmware_packet_t;

static int fh_bl_crc_check(uint32_t app_addr, uint32_t app_size, uint32_t app_crc)
{
    int ret = 0;
    uint32_t crc = fh_sw_crc32((uint8_t *)app_addr, app_size);
    if (crc == app_crc) {
        FH_BL_PRINT("app crc check passed (%08lX)\r\n", crc);
    } else {
        FH_BL_PRINT("app crc check failed, expected %08lX but got %08lX\r\n", app_crc, crc);
        ret = -1;
    }
    return ret; // 返回0表示校验通过，-1表示校验失败
}

static fh_bl_upgrade_type_e fh_bl_update_check(fh_bl_info_t *info)
{

    // if (fh_key_get_state() == FH_BL_KEY_PRESSED) { // 按住按键开机
    //     FH_BL_PRINT("key pressed, enter upgrade mode\r\n");
    //     return FH_BL_UPGRADE_TYPE_KEY; // 进入升级模式
    // }
    // } else if (info->upgrade_flag == 1) {
    //     FH_BL_PRINT("upgrade flag set, enter upgrade mode\r\n");
    //     return FH_BL_UPGRADE_TYPE_FLAG; // 进入升级模式
    // }
    if (upgrade_check_cb) { // 用户自定义检测(如SD卡固件文件)
        return upgrade_check_cb(info);
    } else {
        return FH_BL_UPGRADE_TYPE_NONE; // 正常启动
    }
}

static int fh_bl_ack(uint32_t pack_id, fh_bl_io_send_t send)
{
    int ret = 0;
    static uint8_t ack_buf[sizeof(fh_stream_frame_t) + sizeof(uint32_t) + sizeof(crc_type)]; // ACK帧缓冲区，包含帧头、tag、length、value和crc; static是因为USB CDC零拷贝发送期间缓冲必须保持有效
    ret = fh_stream_pack(ack_buf, FH_STREAM_TAG_ACK, (value_type *)&pack_id, sizeof(uint32_t)); // 打包ACK帧，tag为ACK，value为pack_id
    return send(ack_buf, ret);
}

int fh_bl_update_io(size_t *app_size, fh_bl_io_read_t read_byte, fh_bl_io_send_t send)
{
    if (read_byte == NULL || send == NULL) {
        return -1;
    }
    uint8_t mem[sizeof(fh_stream_frame_t) + (1 << sizeof(length_type) * 8)];
    fh_stream_frame_t *freame = (fh_stream_frame_t *)mem;
    fh_bl_clear_app();                  //清除APP区域FLASH数据
    static uint32_t pack_id_idx = 0;
    pack_id_idx = 0;                        //重置数据包ID
    for (;;) {
        uint8_t buf;
        if (read_byte(&buf) != 0) {
            continue;
        }
        if (fh_stream_unpack(buf, freame) != FH_STREAM_EVENT_FRAME_RECEIVED) {
            continue;
        }
        fh_bl_firmware_packet_t *packet = (fh_bl_firmware_packet_t *)freame->value; // 把帧数据强制转换为固件数据包结构体指针，方便访问数据包ID和内容
        switch (freame->tag) {
            case FH_STREAM_TAG_DATA: // id在这里判断
                if (packet->pack_id != pack_id_idx || freame->length < sizeof(fh_bl_firmware_packet_t)) { // id不对，丢弃数据，
                    FH_BL_PRINT("packet id mismatch, expected %lu but got %lu\r\n", pack_id_idx, packet->pack_id); //TODO: 这里可以考虑发送一个错误ACK，告诉上位机丢弃这个包，重新发送
                    continue;
                }
                fh_bl_firmware_write(packet->data, freame->length - sizeof(packet->pack_id)); // 写入数据到flash，去掉数据包ID的长度
                fh_bl_ack(pack_id_idx, send); // 发送ACK
                pack_id_idx++; // 数据包ID加1
                break;
            case FH_STREAM_TAG_CMD: // 接收结束，校验crc跳转到APP
                fh_bl_firmware_finish(app_size); // 写入最后剩下的数据到flash
                if (fh_bl_crc_check(FH_BL_APP_ADDR, *app_size, *(uint32_t *)freame->value) == 0) { // 校验APP的CRC
                    fh_bl_ack(0, send); // 发送升级成功ACK
                    return 0; // 升级成功
                } else { // 校验失败，清除APP区域FLASH数据，重置写入指针，继续等待数据
                    FH_BL_PRINT("app crc check failed\r\n");
                    fh_bl_clear_app();
                    fh_bl_ack(1, send);
                    flash_write_ptr = FH_BL_APP_ADDR; //重置FLASH写入指针
                    write_ptr = 0;           //重置写入缓冲区指针
                    pack_id_idx = 0;             //重置数据包ID
                    return -1;
                }
                break;
            default:
                break;
        }
    }
    return 0;
}

int fh_bl_read_app_metadata(fh_bl_info_t *info)
{
    // Implementation for reading app metadata
    fh_app_metadata_t *metadata = (fh_app_metadata_t *)FH_APP_METADATA_ADDR;
    if (metadata->magic != APP_METADATA_MAGIC) {
        FH_BL_PRINT("app metadata magic mismatch\r\n");
        return -1; // Metadata magic mismatch
    }
    // Copy metadata to info structure
    strncpy(info->app_name, metadata->app_name, sizeof(info->app_name) - 1);
    info->app_name[sizeof(info->app_name) - 1] = '\0';
    strncpy(info->app_build_time, metadata->build_time, sizeof(info->app_build_time) - 1);
    info->app_build_time[sizeof(info->app_build_time) - 1] = '\0';
    info->app_version = metadata->app_version;
    info->app_addr = metadata->app_addr;
    return 0;
}

static void fh_bl_hello(fh_bl_info_t *info)
{
    FH_BL_PRINT("\r\n");
    FH_BL_PRINT("=================fh bootloader v1.0=====================\r\n");
    FH_BL_PRINT("Bootloader version: %08lx\r\n", info->boot_version);
    FH_BL_PRINT("Bootloader build time: %s\r\n", info->boot_build_time);
    FH_BL_PRINT("Software upgrade flag: %lu\r\n", info->upgrade_flag);
    FH_BL_PRINT("App name: %s\r\n", info->app_name);
    FH_BL_PRINT("App version: %08lx\r\n", info->app_version);
    FH_BL_PRINT("App build time: %s\r\n", info->app_build_time);
    FH_BL_PRINT("App size: %lu B\r\n", info->app_size);
    FH_BL_PRINT("=========================================================\r\n");
    FH_BL_PRINT("=========================================================\r\n");
}

/**
 * @brief 跳转至app程序
 *
 * @param app_addr
 * @return int 指针不合法返回-1
 */
static int fh_bl_jmp_to_app(int app_addr)
{
    typedef void (*app_fun_t)(void);
    app_fun_t app_fun = (app_fun_t)*(uint32_t *)(app_addr + 4);
    // Reset Hanlder 合法性检查
    if(((uint32_t)app_addr&0xFFF00000) != 0x08000000) {   //检查Reset Handler.(0x080x xxxx)
        return -1;
    }
    // 检查栈顶指针合法性
    if(((*(uint32_t*)app_addr)&0x2FFC0000) != 0x20000000) {   //检查栈顶地址是否合法.(0x2000 0000 ~ 0x2003 0000)
        return -1;
    }
    __disable_irq();
    //停用 HAL 和系统节拍
    HAL_DeInit();
    SysTick->CTRL = 0;
    SysTick->LOAD = 0;
    SysTick->VAL  = 0;
    //清除 NVIC 状态
    for (uint32_t i = 0; i < 8; i++) {
        NVIC->ICER[i] = 0xFFFFFFFF;
        NVIC->ICPR[i] = 0xFFFFFFFF;
    }
    //重定位中断向量
    SCB->VTOR = app_addr;
    // Set the MSP to the value at the start of the application
    __set_MSP(*(uint32_t*)app_addr); // app也有设置sp指针
    //再打开中断
    __enable_irq();
    // Jump to the application entry point
    app_fun();
    return -2;
}


fh_bl_info_t bl_info;

static int fh_bl_uart_read_byte(uint8_t *byte) // UART升级数据源: 读UART1环形缓冲
{
    return (Read_RingBuff(&Uart1_RingBuff, byte) == RINGBUFF_OK) ? 0 : -1;
}

static int fh_bl_uart_send(uint8_t *data, uint16_t len) // UART升级ACK发送
{
    return fh_bl_packet_send(data, len) ? -1 : 0;
}

int fh_bl_upgrade(fh_bl_upgrade_type_e upgrade_type)
{
    size_t app_size = 0;
    int update_ret = 0;
    if (upgrade_type == FH_BL_UPGRADE_TYPE_UART) { //UART升级
        update_ret = fh_bl_update_io(&app_size, fh_bl_uart_read_byte, fh_bl_uart_send);
    } else if (upgrade_exec_cb) { //走用户自定义回调//
        update_ret = upgrade_exec_cb(&app_size, upgrade_type);
    }
    if (update_ret != 0) {
        // 处理升级失败的情况 软重启
        NVIC_SystemReset();
    }
    FH_BL_PRINT("app upgrade success, size: %u B\r\n", app_size);
    bl_info.app_size = app_size; // 设置app大小
    bl_info.upgrade_flag = 0; // 下载固件后清除升级标志
    FH_BL_PRINT("Upgrade OK! reboot...\r\n");
    HAL_Delay(100);
    fh_bl_info_write(&bl_info);
    NVIC_SystemReset(); // 重启系统
    return 0;
}

fh_bl_boot_status_e fh_bl_boot(fh_bl_pre_app_hook_t pre_app_hook)
{
    fh_bl_boot_status_e ret = BL_BOOT_SUCCESS;
    fh_bl_info_read(&bl_info);
    strncpy(bl_info.boot_build_time, __DATE__ " " __TIME__, sizeof(bl_info.boot_build_time) - 1);
    bl_info.boot_build_time[sizeof(bl_info.boot_build_time) - 1] = '\0';
    bl_info.boot_version = FH_BL_VERSION; // 更新bootloader版本
    fh_bl_read_app_metadata(&bl_info);
    fh_bl_hello(&bl_info);
    if (pre_app_hook) { // 指针校验通过, 即将跳转APP, 先执行用户自定义钩子(此时外设与中断仍可用)
        pre_app_hook(&bl_info);
    }
    fh_bl_upgrade_type_e upgrade_type = fh_bl_update_check(&bl_info);
    if (upgrade_type != FH_BL_UPGRADE_TYPE_NONE) { // 需要升级
        ret = BL_BOOT_NEED_UPGRADE;
        FH_BL_PRINT("enter upgrade mode\r\n");
        fh_bl_upgrade(upgrade_type);
    } else { // 正常启动app
        ret = BL_BOOT_SUCCESS;
        fh_bl_info_write(&bl_info);
        FH_BL_PRINT("Boot to app...\r\r\r\r\r\r\r\r\n");
        if (fh_bl_jmp_to_app(FH_BL_APP_ADDR) != 0) {
            FH_BL_PRINT("failed to jump to app\r\n");
            FH_BL_PRINT("MSP Err!!!\r\n");
            FH_BL_PRINT("Reboot ...\r\n");
            HAL_Delay(2000);
            NVIC_SystemReset();
        }
    }
    return ret; 
}