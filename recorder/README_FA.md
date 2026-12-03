# SA-MP Recorder — آزمایش موتور TSDC

ضبط‌کنندهٔ داخل بازی برای GTA San Andreas / SA-MP با هستهٔ ASI سی‌ودوبیتی و رابط MoonLoader. ضبط ویدئو و صدا داخل پلاگین انجام می‌شود و به OBS یا FFmpeg خارجی نیاز ندارد.

## نصب

1. فایل `SA-MP-Recorder.asi` را کنار `gta_sa.exe` قرار بده.
2. فایل `moonloader/SA-MP-Recorder.lua` را داخل پوشهٔ `moonloader` کپی کن.
3. بازی را اجرا کن و دستور `/record` را وارد کن.
4. رزولوشن، FPS، Bitrate و ضبط صدای سیستم را انتخاب کن.
5. خروجی MP4 در پوشهٔ `Recordings` ذخیره می‌شود.

نیازمندی‌ها: ASI Loader، MoonLoader، mimgui، ویندوز ۷ یا جدیدتر با Media Foundation فعال.

## موتور Capture

این شاخه مسیر آزمایشی **TSDC (Temporal-Spatial Deferred Capture)** را به هستهٔ قبلی متصل می‌کند:

- در زمان نمونه‌برداری، از Backbuffer یک Snapshot مستقل در GPU ساخته می‌شود.
- Snapshot به چهار نوار افقی از همان فریم ثابت تقسیم می‌شود.
- تعداد نوارهایی که در هر Present زمان‌بندی می‌شوند، با نسبت نرخ Present به نرخ ضبط تنظیم می‌شود؛ روی بازی‌های با FPS بالا Readback بین چند Present پخش می‌شود.
- هر نوار به یک Render Target کوچک کپی و با `GetRenderTargetData` به Surface سیستم منتقل می‌شود.
- Event Query بدون `D3DGETDATA_FLUSH` بررسی می‌شود؛ Surface فقط پس از تکمیل Query قفل می‌شود.
- Thread بازی pointer و Pitch را به صف SPSC تحویل می‌دهد؛ Worker با اولویت پایین داده را در بافر از پیش تخصیص‌یافتهٔ فریم کپی می‌کند.
- Frameها به ترتیب Serial/PTS به صف محدود Encoder تحویل می‌شوند تا تکمیل نامرتب نوارها باعث PTS نامرتب نشود.
- اگر صف پر باشد، فریم Drop می‌شود و Thread بازی برای خالی‌شدن صف منتظر نمی‌ماند.
- در صورت پشتیبانی‌نشدن Query یا Surfaceها، Recorder به مسیر سازگاری قبلی برمی‌گردد.

**نکته:** TSDC هنوز یک مسیر آزمایشی است. تقسیم فریم هزینهٔ کل انتقال را حذف نمی‌کند و ممکن است روی برخی درایورها سودی نداشته باشد. این طراحی تلاش می‌کند هزینهٔ هر Present را محدود کند؛ نتیجهٔ واقعی باید روی سیستم و درایور هدف اندازه‌گیری شود. اگر TSDC در سیستم پشتیبانی نشود، رابط Capture path را روی Compatibility نشان می‌دهد.

## پروفایلر و تشخیص گلوگاه

پس از هر ضبط، کنار فایل MP4 یک فایل با پسوند `.profile.csv` در پوشهٔ `Recordings` ساخته می‌شود. برای مثال:

`SA-MP_20261204_153000.profile.csv`

CSV هر یک ثانیه و در پایان ضبط یک ردیف ثبت می‌کند. مقادیر زمان میانگین و بیشینه، تجمعی از شروع همان جلسه‌اند؛ بنابراین می‌توان روند و اثر تغییرات بار را در طول ضبط مقایسه کرد.

ستون‌های مهم:

- `present_interval_avg_us` و `present_fps_avg`: فاصلهٔ متوسط بین فراخوانی‌های Present بازی و نرخ تقریبی حاصل از آن
- `capture_hook_avg_us`: زمان مسیر Capture داخل Hook، شامل کار TSDC یا مسیر سازگاری
- `game_present_avg_us`: زمان CPU داخل فراخوانی اصلی D3D9 Present
- `snapshot_stretch_avg_us`: زمان CPU فراخوانی StretchRect برای Snapshot کوچک‌شده
- `getrendertargetdata_avg_us`: زمان CPU داخل فراخوانی GetRenderTargetData
- `query_getdata_avg_us`: زمان صرف‌شده در فراخوانی‌های Poll کردن Event Query
- `query_fence_latency_avg_us`: فاصلهٔ صدور Query تا اولین Poll موفق؛ این مقدار زمان خالص GPU نیست و فاصلهٔ بین Pollها را هم شامل می‌شود
- `lockrect_avg_us`, `unlockrect_avg_us`, `cpu_copy_avg_us`: هزینهٔ قفل، آزادسازی و کپی CPU
- `submit_callback_avg_us`: زمان تحویل فریم به صف Encoder
- `make_sample_avg_us` و `write_sample_avg_us`: ساخت Sample و فراخوانی Media Foundation
- `audio_queue_wait_avg_us`، عمق/اوج صف‌ها و Dropها: فشار صف‌های صدا و تصویر

**محدودیت تفسیر:** زمان‌های QPC دور فراخوانی‌های D3D9، زمان CPU/درایور در همان فراخوانی را اندازه می‌گیرند؛ به‌تنهایی زمان کامل اجرای GPU را نشان نمی‌دهند. Event Query هم فقط یک شاخص از آماده‌شدن عملیات قبلی می‌دهد. برای مقایسهٔ واقعی FPS و Frame Time، همان صحنه را با تنظیمات ثابت در حالت بدون ضبط، ضبط داخلی و OBS Game Capture آزمایش کن؛ PresentMon یا CapFrameX برای ثبت Frame Time بیرونی مناسب‌اند.

نوشتن CSV روی Thread مربوط به Writer است، نه داخل Hook بازی. با این حال خود زمان‌سنجی QPC چند فراخوانی اضافی در هر فریم ایجاد می‌کند؛ برای همین اعداد را در کنار تست baseline بررسی کن، نه به‌عنوان معیار کاملاً بدون سربار.

## صدا و خروجی

- ویدئو: H.264 در MP4 از طریق Windows Media Foundation
- صدا: AAC از طریق WASAPI Loopback
- صدا مربوط به خروجی پیش‌فرض سیستم است و ممکن است صدای سایر برنامه‌ها را نیز شامل شود؛ جداسازی صدای اختصاصی GTA در این نسخه وجود ندارد.

## Build از سورس

پروژه با CMake و MSVC برای Win32/x86 ساخته می‌شود. MinHook هنگام Build دریافت و به‌صورت static لینک می‌شود.

فایل‌های اصلی:

- `src/recorder.cpp` — ASI، Media Foundation، WASAPI و Hookهای D3D9
- `src/tsdc_capture.h`
- `src/tsdc_capture.cpp` — Snapshot، زمان‌بندی Stripeها، Event Query، SPSC Queue و Worker
- `CMakeLists.txt` — ساخت هر دو فایل Capture در target نهایی

GitHub Actions خروجی نصب‌شدنی `SA-MP-Recorder-TestBuild-Win32.zip` را می‌سازد.

## محدودیت‌ها و موارد نیازمند تست

- روی سخت‌افزار واقعی هنوز باید افت FPS، صدک ۹۵ زمان Present، زمان Readback و نرخ Drop اندازه‌گیری شود.
- پشتیبانی از `D3DQUERYTYPE_EVENT`، فرمت Backbuffer و StretchRect به درایور بستگی دارد.
- مسیر Compatibility همان Readback قدیمی است و می‌تواند افت FPS بیشتری داشته باشد.
- Device Reset منابع TSDC را روی Thread مالک Device آزاد و پس از Reset دوباره ایجاد می‌کند.
- Stop درخواست آزادسازی را به Present بعدی می‌فرستد تا D3D9 از Thread اشتباه فراخوانی نشود؛ سپس MP4 نهایی می‌شود.
