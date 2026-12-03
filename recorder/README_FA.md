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

## تشخیص عملکرد داخل بازی

هنگام ضبط، پنل این موارد را نشان می‌دهد:

- مسیر Capture فعال: `TSDC Deferred` یا `Compatibility`
- تعداد فریم‌های تحویل‌شده به صف
- تعداد Dropها
- بیشترین زمان کار OnPresent ثبت‌شده توسط TSDC
- میانگین زمان فراخوانی انتقال نوار (StretchRect + GetRenderTargetData)

زمان‌های نمایش‌داده‌شده، معیار مقایسه‌اند و تضمین‌کنندهٔ افت FPS مشخصی نیستند. تست قبل/حین ضبط را در صحنهٔ ثابت و با رزولوشن و FPS یکسان انجام بده.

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
