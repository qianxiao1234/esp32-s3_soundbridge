#pragma once

/* 启动 LCD UI：初始化屏幕并创建周期刷新任务。
 * 顶栏显示 USB/DLNA/CAST 三来源并按当前音源高亮；
 * 中部显示歌名/歌手（等比间距居中）；底部音量条跟随 ap_volume()。 */
void lcd_ui_start(void);
