# Tensho Recorder v3.1 — تغییرات نسخهٔ انتشار آزمایشی

## توقف امن TSDC

- Stop ابتدا Snapshotهای پذیرفته‌شده را Drain می‌کند و بعد Worker کپی را متوقف می‌کند.
- Queryهای GPU با Flush اولیه و Poll محدود بررسی می‌شوند.
- Callback صف Encoder در حالت Drain اجازهٔ انتظار محدود روی Worker را دارد؛ مسیر عادی Present هرگز منتظر خالی‌شدن صف نمی‌ماند.
- Timeout محدود است؛ فریم‌های ناتمام Drop می‌شوند و MP4 همچنان وارد مرحلهٔ Finalize می‌شود.

## آماده‌سازی نسخهٔ انتشار

- خروجی خودکار `.profile.csv` و زمان‌گیری‌های Profiler حذف شدند.
- Writer برای دریافت Packet منتظر شرط صف می‌ماند؛ بیدارشدن دوره‌ای فقط برای نوشتن CSV وجود ندارد.
- GUI قرمز/تیرهٔ Tensho با وضعیت موتور، زمان ضبط، Pause/Resume، Save & Stop و تنظیمات رزولوشن/FPS/Bitrate.
- انیمیشن فقط به شکل پالس سبک در نشانگر وضعیت استفاده شده است.
- کارت متنی و مینیمال Telegram با شناسهٔ `@TenshoRecords` و دکمهٔ بازکردن `t.me/TenshoRecords`؛ بدون تصویر یا بنر.
- پیام شروع بازی: `In-game screen recorder by Tensho is ready.` و راهنمای `Type /record to open the recording studio.`

## نکتهٔ تست

این تغییرات باید با MSVC Win32 کامپایل و سپس در SA-MP آزمایش شوند. مخصوصاً ضبط چنددقیقه‌ای، توقف با TSDC روشن، سلامت MP4 نهایی و همگام‌بودن صدا/تصویر نیازمند تست واقعی هستند.