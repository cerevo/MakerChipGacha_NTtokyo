#include "esp_netif.h"
#include "esp_wifi.h"
#include "esp_event.h"
#include "driver/ledc.h"

#include "common.h"
#include "lcd_ips.h"
#include "wifi_config.h"

#include "web_config.h"
#include <time.h>

// 入金データの実体定義
coin_data_t bank_data = {0};

QueueHandle_t coin_event_queue = NULL;
SemaphoreHandle_t nvs_mutex = NULL;  // NVS保存の排他制御用
SemaphoreHandle_t lcd_mutex = NULL;  // LCD表示の排他制御用
QueueHandle_t lcd_update_queue = NULL;  // LCD更新要求用キュー

// システム状態管理
system_state_t current_system_state = SYSTEM_STATE_IDLE;
SemaphoreHandle_t system_state_mutex = NULL;
QueueHandle_t purchase_button_queue = NULL;

// パルスカウント用の変数（精度向上のため追加変数）
static volatile uint32_t pulse_count = 0;
static volatile TickType_t last_pulse_time = 0;
static volatile TickType_t first_pulse_time = 0;
static volatile bool pulse_sequence_active = false;

// パルス品質検証用の変数
static volatile uint32_t pulse_intervals[20];  // パルス間隔履歴（最大20パルス）
static volatile uint8_t interval_index = 0;

// パルス統計用変数（取りこぼし監視）
static volatile uint32_t total_interrupts = 0;     // 総割り込み回数
static volatile uint32_t debounce_filtered = 0;    // デバウンスでフィルタされた回数
static volatile uint32_t valid_pulses = 0;         // 有効パルス数
static volatile uint32_t unknown_pulses = 0;       // 不明パルス数
static volatile uint32_t rejected_quality = 0;     // 品質不良で拒否された回数

// 500円認識ログ用実体
log_entry_t log_entries[MAX_LOG_ENTRIES] = {0};
uint16_t log_count = 0;

// システム状態管理関数
void set_system_state(system_state_t new_state) {
    if (system_state_mutex != NULL) {
        xSemaphoreTake(system_state_mutex, portMAX_DELAY);
        current_system_state = new_state;
        xSemaphoreGive(system_state_mutex);
        ESP_LOGI(TAG, "システム状態変更: %d", new_state);
    }
}

system_state_t get_system_state(void) {
    system_state_t state = SYSTEM_STATE_IDLE;
    if (system_state_mutex != NULL) {
        xSemaphoreTake(system_state_mutex, portMAX_DELAY);
        state = current_system_state;
        xSemaphoreGive(system_state_mutex);
    }
    return state;
}

esp_err_t load_log_from_nvs(void) {
    nvs_handle_t nvs_handle;
    esp_err_t err = nvs_open(BUY_LOG_NAMESPACE, NVS_READONLY, &nvs_handle);
    if (err != ESP_OK) return err;
    size_t size = sizeof(log_entries);
    err = nvs_get_blob(nvs_handle, BUY_LOGS, log_entries, &size);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        log_count = 0;
        err = ESP_OK;
    }
    nvs_get_u16(nvs_handle, BUY_COUNT, &log_count);
    nvs_close(nvs_handle);
    return err;
}
esp_err_t save_log_to_nvs(void) {
    if (xSemaphoreTake(nvs_mutex, pdMS_TO_TICKS(1000)) != pdTRUE) return ESP_ERR_TIMEOUT;
    nvs_handle_t nvs_handle;
    esp_err_t err = nvs_open(BUY_LOG_NAMESPACE, NVS_READWRITE, &nvs_handle);
    if (err != ESP_OK) { xSemaphoreGive(nvs_mutex); return err; }
    nvs_set_blob(nvs_handle, BUY_LOGS, log_entries, log_count * sizeof(log_entry_t));
    nvs_set_u16(nvs_handle, BUY_COUNT, log_count);
    err = nvs_commit(nvs_handle);
    nvs_close(nvs_handle);
    xSemaphoreGive(nvs_mutex);
    return err;
}
void add_chip_buy_log(time_t now) {
    if (log_count < MAX_LOG_ENTRIES) {
        log_entries[log_count].timestamp = (uint32_t)now;
        log_count++;
        save_log_to_nvs();
    }
}
uint16_t get_chip_buy_count(void) {
    return log_count;
}
void set_chip_buy_count(uint16_t count) {
    log_count = count;
}

esp_err_t reset_buy_count(void) {
    nvs_handle_t nvs_handle;
    esp_err_t err = nvs_open(BUY_LOG_NAMESPACE, NVS_READWRITE, &nvs_handle);
    if (err != ESP_OK) return err;
    err = nvs_set_u16(nvs_handle, BUY_COUNT, 0); // BUY_COUNTを0に
    if (err == ESP_OK){
        set_chip_buy_count(0); // メモリ上のカウントも0に
        err = nvs_commit(nvs_handle);
    }
    nvs_close(nvs_handle);
    lcd_display_request(LCD_STATE_DATE_TIME);
    return err;
}

// 最新の500円ログを取得する
// out_entries: 取得先配列, max_entries: 最大取得数
// 戻り値: 実際に取得した件数
uint16_t get_chip_buy_logs(log_entry_t *out_entries, uint16_t max_entries) {
    uint16_t count = (log_count < max_entries) ? log_count : max_entries;
    for (uint16_t i = 0; i < count; i++) {
        out_entries[i] = log_entries[i];
    }
    return count;
}

void log_list_serial_output(void) {
    uint16_t chips = 0;
    if (load_log_from_nvs() == ESP_OK) {
        log_entry_t *tmp_entries = malloc(sizeof(log_entry_t) * MAX_LOG_ENTRIES);
        if (tmp_entries) {
            chips = get_chip_buy_logs(tmp_entries, MAX_LOG_ENTRIES);
            printf("--- Maker Chip購入履歴（購入数:%u）---\n", chips);
            for (uint16_t i = 0; i < chips; i++) {
                time_t t = (time_t)tmp_entries[i].timestamp;
                struct tm tm_info;
                localtime_r(&t, &tm_info);
                char buf[32];
                strftime(buf, sizeof(buf), "%Y/%m/%d %H:%M:%S", &tm_info);
                printf("%2u: %s\n", i+1, buf);
            }
            printf("--------------------------------------\n");
            free(tmp_entries);
        } else {
            printf("購買ログ一時バッファの確保に失敗\n");
        }
    } else {
            printf("--- Maker Chip購入履歴（購入数:%u）---\n", chips);
            printf("--------------------------------------\n");
    }
    printf("・BOOTボタン短押しでログ出力\n");
    printf("・BOOTボタン5秒長押しでログクリア\n");
    printf("・BOOTボタン10秒長押しでNVS初期化\n");
}

// Web用 購入ログ出力関数
// buf: 出力先バッファ, bufsize: バッファサイズ
// 戻り値: 出力した件数
uint16_t log_list_web_output(char *buf, size_t bufsize) {
    if (!buf || bufsize == 0) return 0;
    uint16_t chips = 0;
    size_t pos = 0;
    if (load_log_from_nvs() == ESP_OK) {
        log_entry_t *tmp_entries = malloc(sizeof(log_entry_t) * MAX_LOG_ENTRIES);
        if (tmp_entries) {
            chips = get_chip_buy_logs(tmp_entries, MAX_LOG_ENTRIES);
            int n = snprintf(buf+pos, bufsize-pos, "--- Maker Chip購入履歴（購入数:%u）---\r\n", chips);
            if (n > 0) pos += n;
            for (uint16_t i = 0; i < chips; i++) {
                time_t t = (time_t)tmp_entries[i].timestamp;
                struct tm tm_info;
                localtime_r(&t, &tm_info);
                char datebuf[32];
                strftime(datebuf, sizeof(datebuf), "%Y/%m/%d %H:%M:%S", &tm_info);
                n = snprintf(buf+pos, bufsize-pos, "%2u: %s\r\n", i+1, datebuf);
                if (n > 0) pos += n;
                if (pos >= bufsize-64) break;
            }
            n = snprintf(buf+pos, bufsize-pos, "--------------------------------------\r\n");
            if (n > 0) pos += n;
            free(tmp_entries);
        } else {
            snprintf(buf, bufsize, "ログ一時バッファ確保失敗\r\n");
        }
    } else {
        snprintf(buf, bufsize, "ログ取得失敗\r\n");
    }
    // // 操作説明を追加
    // size_t remain = bufsize - pos;
    // if (remain > 128) {
    //     snprintf(buf+pos, remain,
    //         "・BOOTボタン短押しでログ出力\r\n・BOOTボタン5秒長押しでログクリア\r\n・BOOTボタン10秒長押しでNVS初期化\r\n");
    // }
    return chips;
}

// リセットボタンチェック機能
void check_reset_button(void)
{
    static TickType_t button_press_start = 0;
    static bool button_pressed = false;
    static int last_button_state = -1;  // 初回の状態変化を検出するため
    
    int button_state = gpio_get_level(LOG_BUTTON_PIN);
    
    // デバッグ：ボタン状態の変化をログ出力
    if (button_state != last_button_state) {
        // ESP_LOGI(TAG, "ボタン状態変化: %d -> %d", last_button_state, button_state);
        last_button_state = button_state;
    }
    
    if (button_state == 0 && !button_pressed) {
        // ボタンが押され始めた
        button_pressed = true;
        button_press_start = xTaskGetTickCount();
        // ESP_LOGI(TAG, "BOOTボタン Pushed");

    } else if (button_state == 1 && button_pressed) {
        // ボタンが離された
        TickType_t press_duration = xTaskGetTickCount() - button_press_start;
        button_pressed = false;
        int press_duration_ms = (int)(press_duration * portTICK_PERIOD_MS);
        // ESP_LOGI(TAG, "BOOTボタン Released（押下時間: %lu ms）", (unsigned long)press_duration_ms);

        if(press_duration_ms > LOG_CLEAR_TIME_MS){
            ESP_LOGI(TAG, "購入履歴をクリアします");
            if(reset_buy_count() == ESP_OK){
                ESP_LOGI(TAG, "購入履歴をクリアしました");
            }else{
                ESP_LOGI(TAG, "購入履歴のクリアに失敗しました");
            }

        }else if(press_duration_ms > LOG_LIST_TIME_MS){
            // ログリストをシリアル出力
            log_list_serial_output();
        }
    } else if (button_state == 0 && button_pressed) {
        // ボタンが押し続けられている
        TickType_t press_duration = xTaskGetTickCount() - button_press_start;
        
        // 1秒ごとに進捗を表示
        static TickType_t last_progress_time = 0;
        if ((press_duration - last_progress_time) > pdMS_TO_TICKS(1000)) {
            // ESP_LOGI(TAG, "リセットボタン長押し中... %lu / %lu ms", 
            //          (unsigned long)(press_duration * portTICK_PERIOD_MS), 
            //          (unsigned long)RESET_HOLD_TIME_MS);
            last_progress_time = press_duration;
        }
        
        if (press_duration > pdMS_TO_TICKS(NVS_FORMAT_TIME_MS)) {
            // 長押し時間に達した
            ESP_LOGI(TAG, "NVS初期化...再起動");
           
            nvs_flash_erase();
            esp_restart(); 
            
            // button_pressed = false; // リセット後はボタン状態もリセット
            // ESP_LOGI(TAG, "リセット完了しました");
        }
    }
}

// チップ送出ボタンチェック機能
void check_chip_eject_button(void)
{
    static TickType_t button_press_start = 0;
    static bool button_pressed = false;
    static int last_button_state = -1;  // 初回の状態変化を検出するため
    
    int button_state = gpio_get_level(CHIP_EJECT_PIN);
    
    // デバッグ：ボタン状態の変化をログ出力
    if (button_state != last_button_state) {
        // ESP_LOGI(TAG, "ボタン状態変化: %d -> %d", last_button_state, button_state);
        last_button_state = button_state;
    }
    
    if (button_state == 0 && !button_pressed) {
        // ボタンが押され始めた（GPIO2 LOW検出）
        button_pressed = true;
        button_press_start = xTaskGetTickCount();
        
        // 残金をゼロにリセット
        if (bank_data.total_value > 0) {
            ESP_LOGI(TAG, "GPIO2 LOW検出 - 残金リセット: %lu円 -> 0円", bank_data.total_value);
            memset(&bank_data, 0, sizeof(bank_data));
            set_system_state(SYSTEM_STATE_IDLE);
            lcd_display_request(LCD_STATE_INSERT);
        }

    } else if (button_state == 1 && button_pressed) {
        // ボタンが離された
        TickType_t press_duration = xTaskGetTickCount() - button_press_start;
        button_pressed = false;
        int press_duration_ms = (int)(press_duration * portTICK_PERIOD_MS);
        // ESP_LOGI(TAG, "BOOTボタン Released（押下時間: %lu ms）", (unsigned long)press_duration_ms);

        if(press_duration_ms > CHIP_EJECT_YOBI_TIME_MS){
            ESP_LOGI(TAG, "予備処理");
        }
    } else if (button_state == 0 && button_pressed) {
        // ボタンが押し続けられている
        TickType_t press_duration = xTaskGetTickCount() - button_press_start;
        
        // 1秒ごとに進捗を表示
        static TickType_t last_progress_time = 0;
        if ((press_duration - last_progress_time) > pdMS_TO_TICKS(1000)) {
            last_progress_time = press_duration;
        }
        
        if (press_duration > pdMS_TO_TICKS(CHIP_EJECT_TIME_MS)) {
            // 長押し時間に達した
            ESP_LOGI(TAG, "メーカチップ送出します");
            servo_min2max();
            vTaskDelay(pdMS_TO_TICKS(1000));
            servo_max2min();
        }
    }
}

// コインセレクタの軽量化された割り込みハンドラ（パルス取りこぼし防止）
void IRAM_ATTR coin_selector_isr_handler(void* arg)
{
    total_interrupts++; // 統計：総割り込み回数
    
    TickType_t current_time = xTaskGetTickCountFromISR();
    
    // 基本的なデバウンス処理（最小限の処理で高速化）
    TickType_t interval_since_last = current_time - last_pulse_time;
    
    // デバウンス処理（チャタリング除去）
    if (interval_since_last < pdMS_TO_TICKS(DEBOUNCE_TIME_MS)) {
        debounce_filtered++; // 統計：デバウンスフィルタ回数
        return; // チャタリングとして無視
    }
    
    // 最小パルス間隔チェック（ノイズパルス除去）
    if (interval_since_last < pdMS_TO_TICKS(MIN_PULSE_INTERVAL_MS)) {
        debounce_filtered++; // 統計：最小間隔フィルタ回数
        return; // 高速すぎるパルスは無視
    }
    
    valid_pulses++; // 統計：有効パルス数
    
    // 最大パルス間隔チェック（新しいコイン判定のため）
    if (pulse_sequence_active && 
        interval_since_last > pdMS_TO_TICKS(MAX_PULSE_INTERVAL_MS)) {
        // 前のパルス列をタイムアウトとして処理
        uint32_t timeout_event = 2;
        xQueueSendFromISR(coin_event_queue, &timeout_event, NULL);
        
        // 新しいパルス列として開始
        pulse_count = 0;
        interval_index = 0;
    }
    
    // 最初のパルスまたは継続パルス
    if (!pulse_sequence_active) {
        pulse_sequence_active = true;
        first_pulse_time = current_time;
        pulse_count = 0;
        interval_index = 0;
    }
    
    pulse_count++;
    
    // パルス数上限チェック（パルス列の強制分割）
    if (pulse_count >= MAX_PULSE_COUNT) {
        // 連続投入時の安定性向上のため、ログレベルを下げる
        uint32_t split_event = 3;  // 新しいイベント種別
        xQueueSendFromISR(coin_event_queue, &split_event, NULL);
        
        // 現在のパルス列をリセットして新しい列を開始
        pulse_count = 1;  // 現在のパルスを新しい列の最初とする
        interval_index = 0;
        first_pulse_time = current_time;
    }
    
    // パルス間隔記録（軽量化）
    uint32_t interval_ms = (uint32_t)(interval_since_last * portTICK_PERIOD_MS);
    if (pulse_count > 1 && interval_index < 19) {
        pulse_intervals[interval_index] = interval_ms;
        interval_index++;
    }
    
    last_pulse_time = current_time;
    
    // キューに通知（最小限の処理）
    uint32_t event = 1;
    xQueueSendFromISR(coin_event_queue, &event, NULL);
}

// パルス統計情報を表示する関数（パルス取りこぼし監視）
void display_pulse_statistics(void)
{
    ESP_LOGI(TAG, "=== パルス統計情報 ===");
    ESP_LOGI(TAG, "総割り込み回数: %lu回", total_interrupts);
    ESP_LOGI(TAG, "デバウンスフィルタ: %lu回", debounce_filtered);
    ESP_LOGI(TAG, "有効パルス数: %lu回", valid_pulses);
    ESP_LOGI(TAG, "不明パルス数: %lu回", unknown_pulses);
    ESP_LOGI(TAG, "品質不良拒否: %lu回", rejected_quality);
    if (total_interrupts > 0) {
        ESP_LOGI(TAG, "有効パルス率: %.1f%%", (float)valid_pulses * 100.0f / (float)total_interrupts);
    }
    ESP_LOGI(TAG, "=====================");
}

// LCD表示更新要求
void lcd_display_request(lcd_disp_state_t request)
{
    xQueueSend(lcd_update_queue, &request, 0);
}

// LCD表示専用タスク（パルス検知に影響を与えないように分離）
void lcd_display_task(void *pvParameters)
{   
    lcd_disp_state_t update_request;
    while (1) {
        if (xQueueReceive(lcd_update_queue, &update_request, portMAX_DELAY)) {
            // LCD表示更新要求を処理
            lcd_show_request(update_request);
            // ESP_LOGI(TAG, "LCD表示更新要求: %d", update_request);
            vTaskDelay(pdMS_TO_TICKS(100));
        }
    }
}

// 1パルス=100円換算のコインセレクタタスク
// 購入ボタン監視タスク（非同期処理）
void purchase_button_task(void *pvParameters)
{
    ESP_LOGI(TAG, "購入ボタン監視タスク開始");
    TickType_t coin_hold_timer = 0;
    bool coin_hold_active = false;
    
    while (1) {
        system_state_t state = get_system_state();
        
        if (state == SYSTEM_STATE_READY_TO_BUY) {
            // ボタン押下をチェック
            if (ext_button_pressed()) {
                ESP_LOGI(TAG, "購入ボタンが押されました");
                set_system_state(SYSTEM_STATE_PROCESSING);
                
                ext_led_off();
                
                // ロギング（日時記録＆カウント更新）
                add_chip_buy_log(time(NULL));
                
                // MakerChip送出
                servo_min2max();
                
                lcd_display_request(LCD_STATE_THANKS);
                lcd_display_request(LCD_STATE_DATE_TIME);
                
                vTaskDelay(pdMS_TO_TICKS(1000));
                servo_max2min();
                vTaskDelay(pdMS_TO_TICKS(2000));
                
                // 購入完了後、500円分のみ減額し残金を保持
                uint32_t remaining_value = bank_data.total_value - 500;
                uint32_t remaining_pulses = remaining_value / 100;
                
                bank_data.total_value = remaining_value;
                bank_data.total_pulse_count = remaining_pulses;
                
                ESP_LOGI(TAG, "購入完了 - 500円減額、残金: %lu円", remaining_value);
                
                // 残金に応じて状態を決定
                if (remaining_value >= 500) {
                    // 残金で再度購入可能
                    set_system_state(SYSTEM_STATE_READY_TO_BUY);
                    lcd_display_request(LCD_STATE_PRESS_BUTTON);
                    ESP_LOGI(TAG, "残金で再購入可能");
                } else if (remaining_value > 0) {
                    // 残金あり、追加投入待ち
                    set_system_state(SYSTEM_STATE_COIN_INSERTED);
                    lcd_display_request(LCD_STATE_AMOUNT);
                    ext_led_off();
                    ESP_LOGI(TAG, "残金あり、追加投入待ち");
                } else {
                    // 残金なし、アイドル状態
                    set_system_state(SYSTEM_STATE_IDLE);
                    lcd_display_request(LCD_STATE_INSERT);
                    ESP_LOGI(TAG, "残金なし、アイドル状態");
                }
                
            } else {
                // LEDを点滅させてボタン押下を促す
                ext_led_on();
                vTaskDelay(pdMS_TO_TICKS(200));
                ext_led_off();
                vTaskDelay(pdMS_TO_TICKS(200));
            }
        } else {
            // その他の状態では通常の待機
            vTaskDelay(pdMS_TO_TICKS(100));
        }
    }
}

void coin_selector_task(void *pvParameters)
{
    uint32_t event;
    // ESP_LOGI(TAG, "*** コインセレクタタスクが開始されました ***");
    vTaskDelay(pdMS_TO_TICKS(2000));
    // ESP_LOGI(TAG, "コインセレクタタスク - 検知を開始します");

    while (1) {
        if (xQueueReceive(coin_event_queue, &event, pdMS_TO_TICKS(PULSE_TIMEOUT_MS))) {
            // event==1: パルス受信、event==2/3: 無視
        } else {
            // タイムアウト - パルス列の終了と判定
            if (pulse_count > 0 && pulse_sequence_active) {
                ESP_LOGI(TAG, "パルス列終了: %luパルス", pulse_count);
                
                // 1パルス=100円の単純計算（外部コインセレクタが種別判別済み）
                system_state_t current_state = get_system_state();
                uint32_t pulse_value = pulse_count * 100;  // 1パルス=100円
                
                // システム状態に関係なく常にコイン投入量を累積
                bank_data.total_pulse_count += pulse_count;
                bank_data.total_value += pulse_value;
                ESP_LOGI(TAG, "コイン受信: %luパルス (%lu円) 合計: %lu円", pulse_count, pulse_value, bank_data.total_value);
                
                // システム状態を更新
                if (bank_data.total_value >= 500) {
                    if (current_state != SYSTEM_STATE_PROCESSING) {
                        set_system_state(SYSTEM_STATE_READY_TO_BUY);
                        lcd_display_request(LCD_STATE_PRESS_BUTTON);
                    }
                } else {
                    if (current_state == SYSTEM_STATE_IDLE || current_state == SYSTEM_STATE_COIN_INSERTED) {
                        set_system_state(SYSTEM_STATE_COIN_INSERTED);
                    }
                    lcd_display_request(LCD_STATE_AMOUNT);
                    ext_led_off();
                }
                pulse_count = 0;
                pulse_sequence_active = false;
                interval_index = 0;
            }
        }
    }
}

// 改良されたGPIO初期化
esp_err_t init_gpio(void)
{
    esp_err_t ret = ESP_OK;
    
    // コインセレクタピンの設定（プルアップ付き入力、ノイズフィルタ有効）
    gpio_config_t io_conf = {
        .pin_bit_mask = (1ULL << COIN_SELECTOR_PIN),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_NEGEDGE  // 立ち下がりエッジで割り込み
    };
    ret = gpio_config(&io_conf);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "GPIO config failed: %s", esp_err_to_name(ret));
        return ret;
    }
    
    // GPIO4にグリッチフィルタを設定（ノイズ除去強化）
    ret = gpio_set_intr_type(COIN_SELECTOR_PIN, GPIO_INTR_NEGEDGE);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "GPIO interrupt type set failed: %s", esp_err_to_name(ret));
        return ret;
    }
    
    // リセットボタンピンの設定（プルアップ付き入力）
    gpio_config_t reset_conf = {
        .pin_bit_mask = (1ULL << LOG_BUTTON_PIN),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE
    };
    ret = gpio_config(&reset_conf);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Reset button GPIO config failed: %s", esp_err_to_name(ret));
        return ret;
    }
    // チップ排出ボタンピンの設定（プルアップ付き入力）
    gpio_config_t chip_eject_conf = {
        .pin_bit_mask = (1ULL << CHIP_EJECT_PIN),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE
    };
    ret = gpio_config(&chip_eject_conf);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Chip eject button GPIO config failed: %s", esp_err_to_name(ret));
        return ret;
    }
    
    // 割り込みハンドラのインストール
    ret = gpio_install_isr_service(0);
    if (ret != ESP_OK && ret != ESP_ERR_INVALID_STATE) {
        ESP_LOGE(TAG, "GPIO ISR service install failed: %s", esp_err_to_name(ret));
        return ret;
    }
    
    // 割り込みハンドラの追加
    ret = gpio_isr_handler_add(COIN_SELECTOR_PIN, coin_selector_isr_handler, (void*) COIN_SELECTOR_PIN);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "GPIO ISR handler add failed: %s", esp_err_to_name(ret));
        return ret;
    }
    // thank you LED用GPIOの初期化（旧）
    // gpio_set_direction(THANKYOU_LED_PIN, GPIO_MODE_OUTPUT);
    // thankyou_led_off();
    // 外部LED用GPIOの初期化
    gpio_set_direction(EXT_LED_PIN, GPIO_MODE_OUTPUT);
    ext_led_off();

    // オンボードLEDはPWM（LEDC）専用とし、通常GPIO初期化は行わない

    // 外部ボタン用GPIOの初期化（プルアップ付き入力）
    gpio_config_t ext_btn_conf = {
        .pin_bit_mask = (1ULL << EXT_BUTTON_PIN),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE
    };
    ret = gpio_config(&ext_btn_conf);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Ext button GPIO config failed: %s", esp_err_to_name(ret));
        return ret;
    }
    ESP_LOGI(TAG, "GPIO initialized successfully");
    return ESP_OK;
}

// メイン関数

void app_main(void)
{
    // 日本時間（JST）にタイムゾーン設定
    setenv("TZ", "JST-9", 1);
    tzset();
    ESP_LOGI(TAG, "--Maker Chip Gacha-- 開始");
    
    // NVS初期化
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);
    load_log_from_nvs();
    ESP_LOGI(TAG, "NVSが初期化されました");
    
    // システム状態を初期化
    current_system_state = SYSTEM_STATE_IDLE;

    // ネットワーク初期化は一度だけ
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());

    esp_netif_create_default_wifi_ap();
    esp_netif_create_default_wifi_sta();

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID, &wifi_event_handler, NULL, NULL));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP, &wifi_event_handler, NULL, NULL));

    // // 保存された合計パルス数を読み込み
    // load_bank_data_from_nvs();

    // // 購買ログ
    // log_list_serial_output();

    // Wi-Fi/NTP関連は別タスクで実行
    start_wifi_setup_task();
    
    // パルス検出関連変数の初期化
    pulse_count = 0;
    pulse_sequence_active = false;
    interval_index = 0;
    last_pulse_time = 0;
    first_pulse_time = 0;
    
    // パルス統計変数の初期化
    total_interrupts = 0;
    debounce_filtered = 0;
    valid_pulses = 0;
    unknown_pulses = 0;
    rejected_quality = 0;
    
    // キューの作成
    coin_event_queue = xQueueCreate(10, sizeof(uint32_t));
    if (coin_event_queue == NULL) {
        ESP_LOGE(TAG, "Failed to create coin event queue");
        return;
    }
    
    // LCD更新要求キューの作成
    lcd_update_queue = xQueueCreate(5, sizeof(uint8_t));
    if (lcd_update_queue == NULL) {
        ESP_LOGE(TAG, "Failed to create LCD update queue");
        return;
    }
    
    // システム状態管理用ミューテックスの作成
    system_state_mutex = xSemaphoreCreateMutex();
    if (system_state_mutex == NULL) {
        ESP_LOGE(TAG, "Failed to create system state mutex");
        return;
    }
    
    // 購入ボタン通知キューの作成
    purchase_button_queue = xQueueCreate(5, sizeof(uint8_t));
    if (purchase_button_queue == NULL) {
        ESP_LOGE(TAG, "Failed to create purchase button queue");
        return;
    }
    
    // NVS保存用ミューテックスの作成
    nvs_mutex = xSemaphoreCreateMutex();
    if (nvs_mutex == NULL) {
        ESP_LOGE(TAG, "Failed to create NVS mutex");
        return;
    }
    
    // LCD表示用ミューテックスの作成
    lcd_mutex = xSemaphoreCreateMutex();
    if (lcd_mutex == NULL) {
        ESP_LOGE(TAG, "Failed to create LCD mutex");
        return;
    }
    
    // GPIO初期化
    ret = init_gpio();
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "GPIO initialization failed");
        return;
    }
    // LEDCフェード機能インストール（初期化時のみ）
    ledc_fade_func_install(0);
    
    // コインセレクタタスクを早期に作成（最高優先度）
    xTaskCreate(coin_selector_task, "coin_selector", 2048, NULL, 20, NULL);  // 最高優先度20
    // ESP_LOGI(TAG, "コインセレクタタスクを開始しました（最高優先度）");
    
    // 購入ボタン監視タスクを作成（高優先度）
    xTaskCreate(purchase_button_task, "purchase_button", 2048, NULL, 15, NULL);  // 高優先度15
    ESP_LOGI(TAG, "購入ボタン監視タスクを開始しました");
    
    // LCD表示タスクを作成（低優先度）
    xTaskCreate(lcd_display_task, "lcd_display", 2048, NULL, 5, NULL);  // 低優先度5
    // ESP_LOGI(TAG, "LCD表示タスクを開始しました（低優先度）");
    
    // LCD初期化
    ret = lcd_init();
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "LCD initialization failed: %s", esp_err_to_name(ret));
        // LCDエラーでも処理を続行
    } else {
        // ESP_LOGI(TAG, "LCD初期化が完了しました");
        // 初期画面表示要求はdisplay_bank_status()に統一
    }
    lcd_display_request(LCD_STATE_TITLE); // タイトル画面表示要求
    lcd_display_request(LCD_STATE_STARTING);    //起動中画面表示

    // ボタンの初期状態を確認
    gpio_get_level(LOG_BUTTON_PIN);
    // int initial_button_state = gpio_get_level(LOG_BUTTON_PIN);
    // ESP_LOGI(TAG, "リセットボタン初期状態: %d （0=押下、1=未押下）", initial_button_state);
    gpio_get_level(CHIP_EJECT_PIN);
    
    // // 現在の入金状態をシリアルに表示（復元されたデータ）
    // ESP_LOGI(TAG, "前回の合計パルス数を復元しました");
    // display_bank_status();
    
    ESP_LOGI(TAG, "--Maker Chip Gacha-- 準備完了");
    ESP_LOGI(TAG, "");
    // ESP_LOGI(TAG, "GPIO%d にコインセレクタを接続してください", COIN_SELECTOR_PIN);
    
    // ESP_LOGI(TAG, "*** メインループ開始 - 時刻:%lu ***", xTaskGetTickCount());
    
    // onboard_led_pwm_fade_test(); // フェードテスト

    // PWM初期化
    ledc_setup();

    // メインループ
    int loop_count = 0;
    while (1) {
        // リセットボタンのチェック
        check_reset_button();
        // チップ送出ボタンのチェック
        check_chip_eject_button();

        vTaskDelay(pdMS_TO_TICKS(100));  // 10ms間隔での処理

        //for Debug--------------------------
        loop_count++;
        if (loop_count > 10) {
            loop_count = 0;
            // add_chip_buy_log(time(NULL));
        }
    }
    // アプリ終了時にフェード機能アンインストール（必要なら）
    // ledc_fade_func_uninstall();
}
