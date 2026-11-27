# ESP 页面异步加载模式

当页面需要读取 SD 卡、访问网络或解析较大的文件时，耗时操作不应阻塞 LVGL/UI 线程。项目中可以按“worker 的结果是否会改变目标 screen”来选择页面流程。

本文的示例是结构示意，省略了错误处理、对象创建失败检查和项目各页面的具体状态字段。实际代码应使用项目的 `ScreenLvAsync()` 将 UI 回调投递到 LVGL 线程。

## 先明确线程和所有权

- UI/LVGL 线程创建、修改和删除 LVGL 对象，也负责切换 screen。
- worker 执行阻塞 I/O、目录扫描、网络请求和文件解析，不直接访问 LVGL 对象。
- worker 向 UI 传递普通数据，例如字符串、书籍列表或错误码。UI 回调收到数据后，才更新控件或切页。
- 异步结果可能晚于页面退出到达。使用页面代次或请求 token 检查结果是否仍有效，过期结果只释放数据，不碰页面对象。
- 明确每个消息的所有权。投递失败由发送方释放，投递成功后由 UI 回调处理并释放。

`ScreenLvAsync(callback, context)` 把回调放进 UI 队列。显示任务在持有 LVGL 锁时排空队列并调用回调，因此回调按 UI 线程代码编写。

## 模式一：worker 结果决定进入哪个 screen

例如进入一个需要先判断条件的功能，检查结果可能要求进入登录页、错误页或目标内容页。此时先显示一个轻量的中间 screen，避免在 UI 线程等待检查结果。

流程如下：

```text
点击入口
  → 创建并显示“检查中”screen
  → 启动 worker
  → worker 检查并投递结果
  → UI 回调校验 screen 仍有效
  → UI 回调选择并加载目标 screen
```

示意代码：

```cpp
struct CheckResult {
    uint32_t generation;
    bool allowed;
};

void CheckWorker(void* raw) {
    const auto generation = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(raw));
    const bool allowed = ReadConditionFromStorage();  // worker 线程
    auto* result = new CheckResult{generation, allowed};
    if (!ScreenLvAsync(ApplyCheckResult, result)) {
        delete result;
    }
    vTaskDelete(nullptr);
}

void ApplyCheckResult(void* raw) {
    std::unique_ptr<CheckResult> result(static_cast<CheckResult*>(raw));
    if (result->generation != current_generation || !CheckScreenIsActive()) return;
    ScreenLoadReplace(result->allowed ? CreateContentScreen() : CreateLoginScreen());
}

lv_obj_t* CreateCheckScreen() {
    const uint32_t generation = ++current_generation;
    lv_obj_t* root = CreateLoadingPage("正在检查…");  // UI 线程
    StartCheckWorker(generation);
    return root;
}
```

中间 screen 只负责加载提示、取消/返回操作，以及检查结果到达前的页面生命周期。若检查失败与“条件不满足”含义不同，结果应携带明确错误类别，UI 再决定显示错误还是导航。

## 模式二：目标 screen 已确定，screen 有多个 UI 状态

目标 screen 可以立即显示，但其核心内容还未就绪。先显示加载状态或进度，worker 完成后在同一个 screen 内切换到内容状态；失败时显示错误状态。

本地书籍打开就是这种模式：阅读 screen 先显示打开进度，worker 解析 EPUB 等文件，完成后 UI 回调渲染正文或错误。

```text
创建目标 screen
  → 显示 loading/progress 状态
  → 启动 worker 并发送进度消息
  → worker 完成并发送结果
  → UI 回调校验 token
  → 切换为正文状态或错误状态
```

示意代码：

```cpp
void OpenWorker(void* raw) {
    std::unique_ptr<OpenArgs> args(static_cast<OpenArgs*>(raw));
    OpenResult result = ParseBook(args->path);  // worker 线程
    auto* message = new OpenMessage{args->token, std::move(result)};
    if (!ScreenLvAsync(ApplyOpenResult, message)) delete message;
    vTaskDelete(nullptr);
}

void ApplyOpenResult(void* raw) {
    std::unique_ptr<OpenMessage> message(static_cast<OpenMessage*>(raw));
    if (message->token != current_open_token || !ReaderScreenIsActive()) return;
    if (message->result.ok) RenderBookContent(message->result);  // UI 线程
    else ShowOpenError(message->result.error);
}

void BeginOpenBook(const BookInfo& book) {
    current_open_token++;
    ShowOpenProgress(0);  // UI 线程
    StartOpenWorker(book.path, current_open_token);
}
```

进度回调也使用 token。用户取消、离开页面或重新打开另一本书时递增 token，让旧 worker 的迟到进度和结果失效。若 worker 仍持有会被释放的 session 或缓存，应先等待/取消 worker，或推迟资源清理，不能只靠丢弃 UI 消息。

## 模式三：目标 screen 已确定，先显示占位再填数据

当页面结构不需要变化时，可以直接建立完整页面框架，列表初始为空或显示占位。worker 读取数据，UI 收到结果后创建列表项或更新已有控件。

本地书架采用分阶段加载：先创建书架、状态栏、列表区域和页码栏；目录读取在后台进行，目录项返回后填入列表；封面再通过独立 worker 延迟补齐。Wi-Fi 扫描则在现有网络页中更新扫描列表。

```text
创建目标 screen 和固定控件
  → 列表显示占位/旧数据
  → 启动 worker
  → worker 返回数据
  → UI 回调校验页面代次
  → 更新列表内容
```

示意代码：

```cpp
void ListWorker(void* raw) {
    const auto generation = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(raw));
    auto* message = new ListMessage{generation, ReadItemsFromStorage()};
    if (!ScreenLvAsync(ApplyList, message)) delete message;
    vTaskDelete(nullptr);
}

void ApplyList(void* raw) {
    std::unique_ptr<ListMessage> message(static_cast<ListMessage*>(raw));
    if (message->generation != list_generation || !ListScreenIsActive()) return;
    RenderRows(message->items);  // UI 线程
}

lv_obj_t* CreateListScreen() {
    const uint32_t generation = ++list_generation;
    lv_obj_t* root = CreateListPage();
    ShowPlaceholder();
    StartListWorker(generation);
    return root;
}
```

如果保留旧列表直到新数据就绪，用户体验通常更稳定。若先清空列表，则应明确显示加载状态，避免空白被误认为没有数据。

## 如何选择

先问：**读取结果会不会改变目标 screen？**

- 会改变目标 screen：使用中间 screen，等结果回来后再导航。
- 不会改变目标 screen：直接创建目标 screen。
  - 页面在读取阶段需要专门的进度或错误体验：使用多 UI 状态。
  - 页面框架固定，数据只影响列表/标签：先显示占位，再填充数据。

这三种模式共享同一条边界：worker 只产生数据，UI 线程消费数据并操作 LVGL。页面代次、请求 token、消息所有权和 worker 使用资源的生命周期需要一并设计。

## 项目中的参考实现

- 本地书籍打开：`main/display/screen/book_screen/reader/book_open_worker.cc`
- 本地书架和目录分页：`main/display/screen/book_screen/shelf/book_bookshelf.cc`、`main/display/screen/book_screen/shelf/book_shelf_list.cc`
- SD 目录分页 worker：`main/boards/common/storage/sd_directory_page.cc`
- Wi-Fi 扫描：`main/display/screen/network_screen/network_wifi.cc`
- UI 异步队列：`main/display/screen/screen_common_nav.cc`
