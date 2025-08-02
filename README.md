使用esp32s3 的USB接口播放SD卡中的音频文件

在conf.h中配置SD卡引脚，板载LED灯引脚


## 已完成的功能

### 1. MP3封面提取功能

* ✅ 实现了`music_player_extract_cover()`函数
* ✅ 支持从MP3文件的ID3v2标签中提取APIC帧
* ✅ 支持JPEG和PNG格式的封面图片
* ✅ 可以指定保存路径或自动生成路径
* ✅ 在配置中添加了`extract_cover`和`cover_save_path`选项

### 2. UAC设备连接状态检测

* ✅ 实现了`music_player_get_uac_status()`函数
* ✅ 实现了`uac_is_device_connected()`函数
* ✅ 线程安全的设备状态检查

### 3. UAC设备热插拔支持

* ✅ 实现了`music_player_set_uac_hotplug()`函数
* ✅ 添加了UAC事件回调机制
* ✅ 在播放过程中支持UAC设备的连接和断开
* ✅ 支持自动切换输出设备（UAC ↔ I2S）

### 4. 线程安全实现

* ✅ 添加了UAC访问互斥锁（`uac_mutex`）
* ✅ 在所有UAC访问操作中使用互斥锁保护
* ✅ 在UAC设备回调函数中实现线程安全的状态更新
* ✅ 在音频播放循环中实现线程安全的UAC设备访问

### 5. 使用场景处理

* ✅ **未插入UAC设备**：支持等待设备连接或自动切换到I2S输出
* ✅ **多次插拔UAC设备**：通过事件回调和互斥锁确保状态一致性
* ✅ **播放过程中热插拔**：支持无缝切换输出设备

### 6. 新增的API函数

**// 提取MP3封面**

**esp\_err\_t** **music\_player\_extract\_cover**(**music\_player\_handle\_t** **handle**, **const** **char** **\***file\_path**, **const** **char** **\***save\_path**)**;**

**// 获取UAC设备连接状态**

**esp\_err\_t** **music\_player\_get\_uac\_status**(**music\_player\_handle\_t** **handle**, **bool** **\***is\_connected**)**;

**// 设置UAC热插拔支持**

**esp\_err\_t** **music\_player\_set\_uac\_hotplug**(**music\_player\_handle\_t** **handle**, **bool** **enable**)**;**

### 7. 配置增强

**typedef** **struct** **{**

**    **// ... 原有配置 ...

**    **bool** auto\_switch\_output;**        // 自动切换输出设备

**    **bool** extract\_cover;**             // 是否提取封面

**    **const** **char** **\***cover\_save\_path;**    // 封面保存路径

**}** **music\_player\_config\_t**;

### 8. 事件增强

* ✅ 新增了`MUSIC_PLAYER_EVENT_UAC_CONNECTED`事件
* ✅ 新增了`MUSIC_PLAYER_EVENT_UAC_DISCONNECTED`事件
* ✅ 新增了`MUSIC_PLAYER_EVENT_COVER_EXTRACTED`事件

### 9. 堆栈大小优化

* ✅ 增加了USB UAC Host任务的堆栈大小以防止堆栈溢出
* ✅ 增加了其他UAC相关任务的堆栈大小

### 10. 主程序测试增强

* ✅ 启用了所有新功能的测试
* ✅ 添加了封面提取测试
* ✅ 添加了播放控制测试（暂停/恢复/下一首）
* ✅ 添加了UAC状态监控

## 实现要点

1. **线程安全**：使用互斥锁保护所有共享资源访问
2. **错误处理**：在所有关键操作中添加了适当的错误检查
3. **资源管理**：正确管理内存分配和释放
4. **事件机制**：通过回调函数提供异步事件通知
5. **配置灵活性**：支持多种配置选项以适应不同使用场景

代码现在应该能够：

* 在UAC设备连接时自动检测并使用UAC输出
* 在UAC设备断开时自动切换到I2S输出（如果启用）
* 在播放过程中安全地处理UAC设备的热插拔
* 从MP3文件中提取封面并保存到SD卡
* 提供完整的播放状态和UAC连接状态查询
