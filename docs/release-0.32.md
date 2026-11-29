# mgmp 0.32 pre-release

Windows x64; Mewgenics 1.1.21239 (Steam); network protocol 121.
Both players must update and restart the game.

- House defense assigns the actual selected party before opening gear, avoiding
  stale ownership and screen state left over from the previous run.
- The first map vote can wait while the other player has the backpack open.
  Repeated clicks only meow; they cannot confirm travel or accumulate the
  host's go-alone override. Closing the backpack alone does not start travel.
- Includes startup reload and first-battle recovery fixes and cat ownership
  badges across inventory screens.
- In-game mod notes have English text when the game is in English, including
  host departure, waiting, backpack, cat ownership and shared House actions.
- The download contains only the loader, DLL, clean default configuration,
  English/Russian instructions and license. No saves, logs, recordings,
  personal connection settings or debug symbols are included.

Validation: Release build succeeded and all 22 automated tests passed.
These changes still need broader live co-op testing.

## По-русски

- Исправлено назначение выбранных котов игрокам при защите дома.
- Можно выбрать первый тайл, пока другой игрок в рюкзаке. Повторные клики
  мяукают, но не подтверждают переход. Закрытие рюкзака само не запускает ход.
- Включены исправления загрузки и восстановления первого боя, а также
  подписи владельцев котов в окнах инвентаря.
- Для английского языка игры предусмотрены английские тексты записок мода.
- Архив собран с чистыми настройками, без сохранений, логов и личных данных.

Обоим игрокам обновить мод и перезапустить игру. Автотесты не заменяют
дальнейшую проверку в совместной игре.
