// SPDX-License-Identifier: GPL-3.0-or-later
// Localisation tables for the overlay (English, Spanish). One X-macro list holds both languages side by side, so a
// string cannot exist in one language only. Text is UTF-8; every code point must have a glyph in font.cpp (test).
#pragma once
#include <initializer_list>
#include <string>

namespace ngb::overlay {

#define NGB_OVERLAY_STRINGS(X) \
    X(Title, "ngb-switch settings", "Ajustes de ngb-switch") \
    X(PageGraphics, "Graphics", "Gráficos") \
    X(PagePerformance, "Performance", "Rendimiento") \
    X(PageInput, "Input", "Controles") \
    X(PageGeneral, "General", "General") \
    X(PageCheats, "Cheats", "Trucos") \
    X(PageInfo, "Info", "Info") \
    X(PageSave, "Save", "Guardar") \
    X(EditingProfile, "Editing profile", "Perfil en edición") \
    X(ProfileDocked, "Docked", "Sobremesa") \
    X(ProfileHandheld, "Handheld", "Portátil") \
    X(ResPreset, "Resolution", "Resolución") \
    X(ResAuto, "Auto", "Auto") \
    X(Res480, "480p", "480p") \
    X(Res720, "720p", "720p") \
    X(Res1080, "1080p", "1080p") \
    X(ResScaleMode, "Custom scale", "Escala propia") \
    X(ResScale, "Resolution scale", "Escala de resolución") \
    X(Aniso, "Texture filtering", "Filtrado de texturas") \
    X(AnisoValue, "{0}x", "{0}x") \
    X(Shadows, "Shadows", "Sombras") \
    X(ShadowOff, "Off", "Sin sombras") \
    X(ShadowLow, "Low", "Bajas") \
    X(ShadowMedium, "Medium", "Medias") \
    X(ShadowHigh, "High", "Altas") \
    X(Bloom, "Bloom", "Resplandor (bloom)") \
    X(PostProcessing, "Post-processing", "Posprocesado") \
    X(Widescreen, "Widescreen 16:9", "Panorámico 16:9") \
    X(FpsMode, "Frame rate mode", "Modo de fotogramas") \
    X(Fps60, "60 fps", "60 fps") \
    X(Fps30Cap, "30 (no CPU saving)", "30 (no ahorra CPU)") \
    X(Fps30TwoTick, "30 fps (2-tick)", "30 fps (2 ticks)") \
    X(VSync, "V-Sync", "Sincronía vertical") \
    X(Msaa, "Anti-aliasing (MSAA)", "Antialiasing (MSAA)") \
    X(Msaa2x, "MSAA 2x", "MSAA 2x") \
    X(Msaa4x, "MSAA 4x", "MSAA 4x") \
    X(Upscaling, "Upscaling (FSR 1)", "Escalado (FSR 1)") \
    X(UpscalingPerfOnly, "Performance preset only", "Solo con el ajuste Rendimiento") \
    X(MovieUpscaling, "Movie upscaling (FSR 1)", "Escalado de vídeos (FSR 1)") \
    X(Stable30, "Stable 30 (adaptive, EXPERIMENTAL)", "30 estable (adaptativo, EXPERIMENTAL)") \
    X(Even30, "Even 30 pacing (EXPERIMENTAL)", "Ritmo 30 uniforme (EXPERIMENTAL)") \
    X(LowerDetail, "Lower detail under load", "Menos detalle bajo carga") \
    X(Hud, "HUD", "HUD") \
    X(MasterVolume, "Master volume", "Volumen general") \
    X(RoomReverb, "Room reverb", "Reverberación de sala") \
    X(CameraSens, "Camera sensitivity", "Sensibilidad de cámara") \
    X(InvertY, "Invert camera Y", "Invertir cámara en Y") \
    X(InfoClocks, "Clocks", "Relojes") \
    X(InfoClockMgr, "Clock manager", "Gestor de relojes") \
    X(InfoClockMgrHeld, "{0} holds {1}; ngb's overclock can't raise it", "{0} mantiene {1}; el overclock de ngb no puede subirlo") \
    X(InfoGameSpeed, "Game speed", "Velocidad del juego") \
    X(InfoGameSpeedAuto, "60 / 30 lock", "60 / 30 fijo") \
    X(InfoGameSpeedAutoWhy, "60 when light scenes allow, 30 locked otherwise", "60 si la escena es ligera; si no, fijo a 30") \
    X(InfoGameSpeedLock, "30 locked", "fijo a 30") \
    X(InfoGameSpeedLockWhy, "30 locked, game logic at full speed", "fijo a 30, la lógica a velocidad completa") \
    X(InfoGameSpeedCap, "30 shown (cap)", "30 en pantalla (límite)") \
    X(InfoGameSpeedCapWhy, "Screen capped at 30; game logic runs as at 60 (no CPU saving)", "Pantalla limitada a 30; la lógica va como a 60 (no ahorra CPU)") \
    X(InfoStock, "stock", "de fábrica") \
    X(InfoOverclockOn, "overclock {0} (until exit)", "overclock {0} (hasta salir)") \
    X(Overclock, "Overclock (optional)", "Overclock (opcional)") \
    X(OcOff, "Off (stock)", "No (de fábrica)") \
    X(OcMild, "Mild", "Suave") \
    X(OcBoosted, "Boosted", "Alto") \
    X(OcHigh, "Max (hottest, may crash)", "Máximo (más calor, puede fallar)") \
    X(OcRemember, "Remember my overclock choice", "Recordar mi elección de overclock") \
    X(OcWarn1, "Warning: more heat, shorter battery, may be unstable", "Aviso: más calor, menos batería, puede ser inestable") \
    X(OcWarn2, "Starts only when you pick it. Stock on exit, crash, sleep", "Solo al elegirlo. De fábrica al salir, fallar o suspender") \
    X(OcRemembered, "Remembered: {0} (applied at launch; hold L+R+Minus to skip once)", "Recordado: {0} (se aplica al iniciar; mantén L+R+Menos para omitir)") \
    X(NoticeOcRemembered, "Overclock: {0} (remembered)", "Overclock: {0} (recordado)") \
    X(NoticeOcSkipped, "Overclock: remembered {0} skipped this launch", "Overclock: {0} recordado omitido en este inicio") \
    X(NoticeRendererFallback, "deko3d did not start last time: using Vulkan (the previous file is kept as settings.toml.bak)", "deko3d no arrancó la última vez: se usa Vulkan (el archivo anterior está en settings.toml.bak)") \
    X(NoticeSafeBoot, "Safe start: the last two starts ended early, graphics reset to defaults (old file kept as settings.toml.crashed)", "Inicio seguro: los dos últimos inicios terminaron antes de tiempo, gráficos restablecidos (archivo anterior en settings.toml.crashed)") \
    X(NoticeOcSafeMode, "Overclock: last session ended unexpectedly, remembered profile cleared", "Overclock: la sesión anterior terminó mal, perfil recordado borrado") \
    X(StatusOcApplied, "Overclock {0} applied", "Overclock {0} aplicado") \
    X(StatusOcOff, "Overclock off: stock clocks", "Overclock apagado: reloj de fábrica") \
    X(NoticeOcExtCap, "sys-clk caps the GPU at {0} MHz: use the official charger or change sys-clk settings", "sys-clk limita la GPU a {0} MHz: usa el cargador oficial o cambia los ajustes de sys-clk") \
    X(StatusOcFailed, "Overclock failed: {0}", "Overclock falló: {0}") \
    X(StatusOcReleased, "Overclock off: stock clocks restored", "Overclock apagado: reloj de fábrica restaurado") \
    X(InfoAudioOut, "Audio output", "Salida de audio") \
    X(InfoStereo, "stereo (fixed)", "estéreo (fijo)") \
    X(PerfOverlay, "Performance overlay", "Panel de rendimiento") \
    X(Layout, "Controller layout", "Disposición del mando") \
    X(LayoutXbox, "Xbox (positions)", "Xbox (posiciones)") \
    X(LayoutNintendo, "Switch (Nintendo labels)", "Switch (etiquetas Nintendo)") \
    X(LayoutClassic, "Classic (triggers on L/R)", "Clásico (gatillos en L/R)") \
    X(LayoutCustom, "Custom", "Personalizado") \
    X(DiagFace, "Face buttons (Switch=Xbox)", "Botones (Switch=Xbox)") \
    X(DiagShoulder, "Shoulders and triggers", "Hombros y gatillos") \
    X(DiagSystem, "System and stick clicks", "Sistema y clics de stick") \
    X(MapLabel, "Custom: {0}", "Propio: {0}") \
    X(ActResetCustom, "Reset custom layout", "Restablecer disposición propia") \
    X(StatusCustomReset, "Custom layout reset", "Disposición propia restablecida") \
    X(StatusSwapped, "Swapped with {0}", "Intercambiado con {0}") \
    X(Quality, "Quality preset", "Preset de calidad") \
    X(QualityPerformance, "Performance", "Rendimiento") \
    X(QualityBalanced, "Balanced", "Equilibrado") \
    X(QualityQuality, "Quality", "Calidad") \
    X(QualityEnhanced, "Enhanced (experimental)", "Mejorado (experimental)") \
    X(QualityCustom, "Custom", "Personalizado") \
    X(NoteEnhanced, "Experimental: check the frame-time readout", "Experimental: revisa el medidor de tiempo de cuadro") \
    X(NotePerf30, "30 fps cap only in this build: no CPU saving", "Solo límite de 30 fps en esta versión: sin ahorro de CPU") \
    X(StatusEnhancedLocked, "Enhanced is locked until the frame-time readout proves headroom", "Mejorado se bloquea hasta que el medidor demuestre margen") \
    X(FrameHud, "Frame-time readout", "Medidor de tiempo de cuadro") \
    X(Profiler, "Profiler in logs", "Perfilador en registros") \
    X(HudAvg, "avg", "prom") \
    X(HudGame, "game", "juego") \
    X(HudDisplay, "display", "pantalla") \
    X(HudSpeed, "speed", "velocidad") \
    X(HudBudget, "budget", "límite") \
    X(HudOver, "! OVER BUDGET", "! SOBRE EL LÍMITE") \
    X(HudSpikes, "! SPIKES", "! PICOS") \
    X(HudOk, "within budget", "dentro del límite") \
    X(DeadzoneLeft, "Left stick dead zone", "Zona muerta stick izq.") \
    X(DeadzoneRight, "Right stick dead zone", "Zona muerta stick der.") \
    X(Rumble, "Rumble strength", "Intensidad de vibración") \
    X(Percent, "{0}%", "{0}%") \
    X(Language, "Language", "Idioma") \
    X(LangAuto, "Automatic", "Automático") \
    X(LangEn, "English", "English") \
    X(LangEs, "Español", "Español") \
    X(GameLanguage, "Game language", "Idioma del juego") \
    X(GameLangAuto, "Automatic (system)", "Automático (sistema)") \
    X(GameLangEnglish, "English", "Inglés") \
    X(GameLangJapanese, "Japanese", "Japonés") \
    X(GameLangGerman, "German", "Alemán") \
    X(GameLangFrench, "French", "Francés") \
    X(GameLangSpanish, "Spanish", "Español") \
    X(GameLangItalian, "Italian", "Italiano") \
    X(GameLangKorean, "Korean", "Coreano") \
    X(GameLangChinese, "Chinese (Trad.)", "Chino (trad.)") \
    X(GameLangPortuguese, "Portuguese", "Portugués") \
    X(Renderer, "Renderer", "Renderizador") \
    X(RendererVulkan, "Vulkan", "Vulkan") \
    X(RendererDeko3d, "deko3d (experimental)", "deko3d (experimental)") \
    X(HelpRenderer, "Vulkan is proven. deko3d is native and experimental. Restart.", "Vulkan es el probado. deko3d es nativo y experimental. Reinicia.") \
    X(StatusRendererRestart, "Renderer changes after saving and restarting the game", "El renderizador cambia al guardar y reiniciar el juego") \
    X(RestartNow, "Save and restart now", "Guardar y reiniciar ahora") \
    X(HelpRestart, "Saves, closes the game and starts it again with the new renderer.", "Guarda, cierra el juego y lo inicia de nuevo con el nuevo renderizador.") \
    X(StatusRestarting, "Restarting...", "Reiniciando...") \
    X(StatusReopenGame, "Saved. The game closes; open it again to use the new renderer", "Guardado. El juego se cierra; ábrelo de nuevo para usar el nuevo renderizador") \
    X(CheatsMaster, "Enable cheats", "Activar trucos") \
    X(CheatsBlockSaves, "Block game saves while cheats are on", "Bloquear guardado del juego con trucos") \
    X(CheatsNote1, "Cheats change the running game only.", "Los trucos solo cambian el juego en ejecución.") \
    X(CheatsNote2, "They are never written to your game saves.", "Nunca se escriben en tus partidas guardadas.") \
    X(CheatsNote3, "They are off every time the game starts.", "Están apagados cada vez que inicia el juego.") \
    X(CheatsContinue, "Continue", "Continuar") \
    X(CheatsNone, "No cheats for this disc version", "No hay trucos para esta versión del disco") \
    X(HelpCheatsMaster, "Turns every cheat on or off at once. Off at every start.", "Activa o apaga todos los trucos. Apagado en cada inicio.") \
    X(HelpCheatsBlockSaves, "Refuses the game's save writes once a cheat was used.", "Rechaza los guardados del juego tras usar un truco.") \
    X(HelpCheatsContinue, "Show the cheat list.", "Muestra la lista de trucos.") \
    X(HelpCheatRow, "Applies while Enable cheats is on.", "Se aplica mientras Activar trucos esté activo.") \
    X(StatusCheatFailed, "That cheat could not be applied", "No se pudo aplicar ese truco") \
    X(StatusCheatsUnavailable, "Cheats are not available in this build", "Los trucos no están disponibles en esta versión") \
    X(HelpEditProfile, "Y switches the profile you edit. Docked and handheld are separate.", "Y cambia el perfil que editas. Sobremesa y portátil son aparte.") \
    X(HelpLanguage, "Menu language. Automatic follows the console.", "Idioma del menú. Automático sigue a la consola.") \
    X(HelpGameLanguage, "Needs restart. If the disc lacks it, the game uses its default.", "Requiere reinicio. Si el disco no la tiene, usa la suya.") \
    X(HelpProfileSelect, "Auto follows docked or handheld. Forcing docked on handheld is heavy.", "Auto sigue sobremesa o portátil. Forzar sobremesa en portátil pesa.") \
    X(HelpPerfOverlay, "Shows fps and frame time on screen.", "Muestra fps y tiempo de cuadro en pantalla.") \
    X(HelpLargeText, "Bigger menu text.", "Texto del menú más grande.") \
    X(HelpHighContrast, "Black and white menu colours for easier reading.", "Colores del menú en blanco y negro para leer mejor.") \
    X(HelpLayout, "Button layout. Custom lets you remap. The menu chord stays fixed.", "Botones. Propio permite reasignar; el atajo del menú no cambia.") \
    X(HelpMap, "Pick the Switch button that drives this Xbox input (it swaps).", "Elige el botón de Switch para esta entrada Xbox (intercambia).") \
    X(HelpResetCustom, "Back to the Xbox layout table.", "Vuelve a la tabla de Xbox.") \
    X(HelpDeadzone, "Ignores small stick drift. Too high loses fine aim.", "Ignora el desvío leve del stick. Muy alta pierde precisión.") \
    X(HelpRumble, "0 to 100 percent. 0 saves a little power.", "De 0 a 100 %. Con 0 se ahorra algo de batería.") \
    X(HelpCameraSens, "Right-stick camera speed, 25 to 200 percent.", "Velocidad de cámara del stick derecho, de 25 a 200 %.") \
    X(HelpInvertY, "Flips the vertical camera axis.", "Invierte el eje vertical de la cámara.") \
    X(HelpMasterVolume, "Percent of console volume. Applies live.", "Porcentaje del volumen de la consola. Se aplica al instante.") \
    X(HelpRoomReverb, "Original console's room echo on 3D sounds. Off by default.", "Eco de sala de la consola original en sonidos 3D. No por defecto.") \
    X(HelpProfiler, "Writes sampling-profiler lines to the logs. Costs CPU. Restart.", "Escribe líneas del perfilador en los registros. Gasta CPU. Reinicia.") \
    X(HelpFrameHud, "Frame-time graph and over-budget warning. Display only.", "Gráfica de tiempo de cuadro y aviso de límite. Solo muestra.") \
    X(HelpOverclock, "Optional. Applies when picked. Stock on exit, crash and sleep.", "Opcional. Se aplica al elegir. De fábrica al salir o suspender.") \
    X(HelpOcRemember, "Reapply Mild or Boosted at start. L+R+Minus skips once.", "Reaplica Suave o Alto al iniciar. L+R+Menos lo omite una vez.") \
    X(HelpQuality, "Bundles resolution, filtering, MSAA, fps. Editing a row = Custom.", "Agrupa resolución, filtrado, MSAA y fps. Editar una fila = Propio.") \
    X(HelpResPreset, "Internal render height. Auto = 720p handheld, 1080p docked.", "Altura interna de render. Auto = 720p portátil, 1080p sobremesa.") \
    X(HelpResScale, "Used with Custom scale: height = 480 x scale. High costs GPU.", "Con Escala propia: altura = 480 x escala. Alta cuesta GPU.") \
    X(HelpAniso, "Sharper textures at angles, 1x (off) to 16x.", "Texturas más nítidas en ángulo, de 1x (no) a 16x.") \
    X(HelpShadows, "The game's shadow maps on or off. Off costs less GPU.", "Mapas de sombras del juego sí o no. Sin sombras cuesta menos GPU.") \
    X(HelpWidescreen, "16:9 view instead of 4:3. Read at game start: needs a restart.", "Vista 16:9 en vez de 4:3. Se lee al iniciar: requiere reinicio.") \
    X(HelpFpsMode, "60; 30 cap shows every 2nd frame (no CPU saving); 2-tick 30 if built.", "60; 30 límite muestra 1 de cada 2 (sin ahorro); 2 ticks si existe.") \
    X(HelpMsaa, "Smooths edges. Heavy on the GPU; the first change hitches.", "Suaviza bordes. Pesa en la GPU; el primer cambio da un tirón.") \
    X(HelpUpscaling, "FSR 1 upscaler. Used only on the Performance preset.", "Escalador FSR 1. Solo con el ajuste Rendimiento.") \
    X(HelpMovieUpscaling, "FSR 1 on the game's cutscene movies only.", "FSR 1 solo en los vídeos del juego.") \
    X(HelpStable30, "Lowers render quality step by step when 30 fps slips. Experimental.", "Baja la calidad poco a poco si falla el 30 fps. Experimental.") \
    X(HelpEven30, "Each 30 fps frame held two refreshes. Experimental.", "Cada cuadro a 30 fps dura dos refrescos. Experimental.") \
    X(HelpExpStagingKeep, "Keeps GPU upload memory sized between frames. Restart.", "Mantiene la memoria de subida a GPU entre cuadros. Reinicia.") \
    X(HelpExpIoScene, "Reads scene data ahead (64 blocks). Restart.", "Lee datos de escena por adelantado (64 bloques). Reinicia.") \
    X(HelpExpIoNonblock, "Disc reads do not block the game thread. Restart.", "Las lecturas de disco no bloquean el hilo del juego. Reinicia.") \
    X(HelpExpFsrMovie, "Test switch for movie upscaling. Restart.", "Interruptor de prueba del escalado de vídeos. Reinicia.") \
    X(HelpExpBumpmap, "Bump-mapped surfaces on or off. Restart.", "Relieve en superficies sí o no. Reinicia.") \
    X(HelpExpShadows, "Shadow path: map, lit or legacy. Restart.", "Ruta de sombras: map, lit o legacy. Reinicia.") \
    X(HelpExpDrawWait, "Wait for new shaders: all, critical or skip. Restart.", "Esperar shaders nuevos: all, critical o skip. Reinicia.") \
    X(HelpExpRenderSplit, "Parse and record on two threads (1) or one (0). Restart.", "Analiza y graba en dos hilos (1) o uno (0). Reinicia.") \
    X(HelpExpReverb, "Forces room reverb on or off. Applies at once.", "Fuerza la reverberación sí o no. Se aplica al instante.") \
    X(HelpExpSrc, "Audio resampler quality: sinc, cubic or linear. Restart.", "Calidad del remuestreo: sinc, cubic o linear. Reinicia.") \
    X(HelpExpPaceGrace, "Frame pacing grace window, 2 to 8 ms. Restart.", "Margen del ritmo de cuadros, de 2 a 8 ms. Reinicia.") \
    X(HelpExpGfxBackend, "Test override of the renderer: vulkan or deko3d. Restart.", "Fuerza el renderizador de prueba: vulkan o deko3d. Reinicia.") \
    X(HelpExpRyuAb, "Ryu test: guard clip, or CPU path control. Restart.", "Prueba de Ryu: guard clip o control en CPU. Reinicia.") \
    X(HelpExpSelfTest, "Runs the built-in self-test chain on the next starts. Restart.", "Ejecuta la autoprueba integrada en los proximos inicios. Reinicia.") \
    X(HelpExpDkFail, "Next start: deko3d forced to fail, must fall back. Restart.", "Proximo inicio: deko3d falla a proposito y vuelve. Reinicia.") \
    X(HelpActReplayCheck, "Replays the saved frames on deko3d. Log to SD.", "Reproduce los cuadros guardados en deko3d. Registro en la SD.") \
    X(HelpActProbeCheck, "Runs the deko3d probe checks. Log to SD.", "Ejecuta las pruebas de deko3d. Registro en la SD.") \
    X(HelpExpShadowPcf, "Small shadow draws use one compare, not PCF. Restart.", "Sombras pequenas: una comparacion, sin PCF. Reinicia.") \
    X(HelpExpDeviceHold, "Device hold cap in ms: 2 or 0 (none). Restart.", "Tope de espera del dispositivo: 2 o 0 ms. Reinicia.") \
    X(HelpExpDynResCadence, "Dynamic-resolution cadence test. Restart.", "Prueba del ritmo de resolucion dinamica. Reinicia.") \
    X(HelpExpLoadCaches, "Off turns the faster-loading caches off. Restart.", "Off apaga las cachas de carga rapida. Reinicia.") \
    X(HelpExpPusherPark, "Idle pusher spins, then parks. Restart.", "El pusher inactivo espera activo y luego duerme. Reinicia.") \
    X(HelpActCapture, "Saves the next frame to the SD card. Developer use.", "Guarda el siguiente cuadro en la SD. Uso de desarrollo.") \
    X(HelpActExport, "Bundles the logs into one file you can send.", "Reúne los registros en un archivo para enviar.") \
    X(HelpSave, "Writes the working settings to the file.", "Escribe los ajustes actuales en el archivo.") \
    X(HelpApply, "Applies changes waiting for a scene change or restart.", "Aplica los cambios que esperan escena o reinicio.") \
    X(HelpDiscard, "Drops changes not yet saved to the file.", "Descarta los cambios aún sin guardar.") \
    X(HelpResetPage, "Puts this page's settings back to defaults.", "Devuelve esta página a sus valores originales.") \
    X(HelpResetAll, "Puts every setting back to defaults.", "Devuelve todos los ajustes a sus valores originales.") \
    X(HelpOverwrite, "The file is from a newer version. Replace it with this one.", "El archivo es de una versión nueva. Reemplazarlo con este.") \
    X(HelpExit, "Leaves to the homebrew menu. Press A twice.", "Sale al menú homebrew. Pulsa A dos veces.") \
    X(ProfileSelect, "Profile in use", "Perfil en uso") \
    X(ProfileAuto, "Automatic", "Automático") \
    X(LargeText, "Large text", "Texto grande") \
    X(HighContrast, "High contrast", "Alto contraste") \
    X(On, "On", "Sí") \
    X(Off, "Off", "No") \
    X(SaveFile, "Save to file", "Guardar en archivo") \
    X(ApplyPending, "Apply pending changes", "Aplicar cambios pendientes") \
    X(DiscardChanges, "Discard unsaved changes", "Descartar cambios sin guardar") \
    X(ResetPage, "Reset this page to defaults", "Restablecer esta página") \
    X(ResetAll, "Reset everything to defaults", "Restablecer todo") \
    X(OverwriteNewer, "Overwrite file from newer version", "Sobrescribir archivo de versión nueva") \
    X(ExitHomebrew, "Exit to homebrew menu", "Salir al menú homebrew") \
    X(ExitConfirm, "Exit? Press A again, or any other button to stay", "¿Salir? Pulsa A otra vez, u otro botón para quedarte") \
    X(QuitCombo, "Hold + and - to exit: {0}", "Mantén + y - para salir: {0}") \
    X(BootAbort, "Keep holding + to stop the boot: {0}", "Sigue manteniendo + para detener el arranque: {0}") \
    X(FlagNow, "applies now", "se aplica al instante") \
    X(FlagLater, "needs scene change or restart", "requiere cambiar de escena o reiniciar") \
    X(FlagInactive, "applies when that mode is active", "se aplica cuando ese modo esté activo") \
    X(FlagReadOnly, "read-only or unavailable", "solo lectura o no disponible") \
    X(HintMain, "A Select  B Back  </>: Change  ZL/ZR: Page  X: Default  Y: Profile", "A Elegir  B Atrás  </>: Cambiar  ZL/ZR: Página  X: Original  Y: Perfil") \
    X(ConfirmTitle, "Keep this setting?", "¿Mantener este ajuste?") \
    X(ConfirmBody, "Reverting in {0} s", "Se revertirá en {0} s") \
    X(ConfirmKeep, "A Keep", "A Mantener") \
    X(ConfirmRevert, "B Revert", "B Revertir") \
    X(StatusSaved, "Saved to file", "Guardado en archivo") \
    X(StatusSaveFailed, "Save failed: {0}", "Error al guardar: {0}") \
    X(StatusNewer, "File is from a newer version; not overwritten", "El archivo es de una versión más nueva; no se sobrescribió") \
    X(StatusReverted, "Reverted", "Revertido") \
    X(StatusReset, "Reset to defaults", "Valores restablecidos") \
    X(StatusDiscarded, "Unsaved changes discarded", "Cambios sin guardar descartados") \
    X(StatusApplied, "Applied", "Aplicado") \
    X(StatusNothingPending, "Nothing pending", "Nada pendiente") \
    X(StatusUnavailable, "Not available in this build", "No disponible en esta versión") \
    X(PendingBanner, "{0} change(s) wait for a scene change or restart", "{0} cambio(s) esperan un cambio de escena o reinicio") \
    X(UnsavedBanner, "Unsaved changes", "Cambios sin guardar") \
    X(InfoMode, "Console mode", "Modo de consola") \
    X(InfoRender, "Render resolution", "Resolución de render") \
    X(InfoOutput, "Output resolution", "Resolución de salida") \
    X(InfoPending, "Waiting for restart", "Esperando reinicio") \
    X(InfoUnsaved, "Unsaved changes", "Cambios sin guardar") \
    X(InfoWarnings, "Warnings from loading", "Avisos al cargar") \
    X(InfoNone, "none", "ninguno") \
    X(InfoError, "Config error", "Error de configuración") \
    X(InfoDocked, "Docked", "Sobremesa") \
    X(InfoHandheld, "Handheld", "Portátil") \
    X(PerfFps, "FPS", "FPS") \
    X(PerfFrame, "frame", "cuadro") \
    X(PerfCpu, "CPU", "CPU") \
    X(PerfGpu, "GPU", "GPU") \
    X(PerfLate, "late", "tardíos") \
    X(PerfMode, "mode", "modo") \
    X(PerfNoData, "no data yet", "sin datos aún") \
    X(PageExperiments, "Lab", "Lab") \
    X(ExpIntro, "Experiments: A/B switches for test runs (ngb-env.txt)", "Experimentos: interruptores A/B para pruebas (ngb-env.txt)") \
    X(ExpRestart, "Restart needed: {0} change(s) apply at the next start", "Hay que reiniciar: {0} cambio(s) se aplican al volver a iniciar") \
    X(ExpDefault, "Default", "Por defecto") \
    X(ExpStagingKeep, "Keep upload memory", "Mantener memoria de subida") \
    X(ExpIoScene, "Scene read-ahead", "Lectura anticipada de escena") \
    X(ExpIoNonblock, "Non-blocking disc reads", "Lecturas de disco sin bloqueo") \
    X(ExpFsrMovie, "Movie upscaling", "Escalado de vídeos") \
    X(ExpBumpmap, "Bump mapping", "Relieve (bump mapping)") \
    X(ExpShadows, "Shadow path", "Ruta de sombras") \
    X(ExpDrawWait, "Wait for new shaders", "Esperar shaders nuevos") \
    X(ExpRenderSplit, "Render thread split", "Render en hilo aparte") \
    X(ExpReverb, "Room reverb override", "Forzar reverberación") \
    X(ExpSrc, "Audio resampler", "Remuestreo de audio") \
    X(ExpPaceGrace, "Pacing grace (ms)", "Margen de ritmo (ms)") \
    X(ExpGfxBackend, "Renderer (test override)", "Renderizador (prueba)") \
    X(ExpRyuAb, "Ryu A/B (test)", "Ryu A/B (prueba)") \
    X(ExpSelfTest, "Run self-test chain (test)", "Cadena de autoprueba (prueba)") \
    X(ExpDkFail, "deko3d forced fallback test", "Prueba de retorno forzado de deko3d") \
    X(ActReplayCheck, "Replay check (deko3d)", "Comprobar reproduccion (deko3d)") \
    X(ActProbeCheck, "Probe check (deko3d)", "Comprobar sonda (deko3d)") \
    X(ExpShadowPcf, "Shadow PCF test", "Prueba de PCF de sombras") \
    X(ExpDeviceHold, "Device hold cap (test)", "Tope de espera de dispositivo (prueba)") \
    X(ExpDynResCadence, "Dyn-res cadence (test)", "Ritmo de res. dinamica (prueba)") \
    X(ExpLoadCaches, "Load caches (test)", "Cachas de carga (prueba)") \
    X(ExpPusherPark, "Pusher spin-then-park", "Pusher: espera adaptativa") \
    X(ActCaptureFrame, "Capture next frame (developer, stays on SD)", "Capturar el siguiente fotograma (desarrollo, queda en la SD)") \
    X(ActExportLogs, "Export logs (one file to send)", "Exportar registros (un archivo)") \
    X(StatusExpLive, "Applied now, saved to ngb-env.txt", "Aplicado ya, guardado en ngb-env.txt") \
    X(StatusExpLater, "Saved to ngb-env.txt: restart needed", "Guardado en ngb-env.txt: hay que reiniciar") \
    X(StatusExpFailed, "Could not write ngb-env.txt: {0}", "No se pudo escribir ngb-env.txt: {0}") \
    X(StatusCheckPass, "{0}: PASS", "{0}: CORRECTO") \
    X(StatusCheckFail, "{0}: FAIL", "{0}: ERROR") \
    X(StatusExported, "Logs saved: {0}", "Registros guardados: {0}") \
    X(StatusExportFailed, "Export failed: {0}", "Error al exportar: {0}") \
    X(StatusCaptureArmed, "Close the menu: the next frame goes to {0}", "Cierra el menú: el siguiente fotograma va a {0}") \
    X(StatusCaptureFailed, "Capture not started: {0}", "Captura no iniciada: {0}")

enum class Str : int {
#define X(id, en, es) id,
    NGB_OVERLAY_STRINGS(X)
#undef X
    Count
};

enum class Lang : int { En, Es, Count };

const char* tr(Lang lang, Str id);
// Resolves general.language ("auto", "en", "es", "es-MX", "es_ES"...) to a table. "auto" uses system_default.
Lang lang_from_code(const std::string& code, Lang system_default = Lang::En);
const char* lang_code(Lang lang);
// Replaces {0}, {1}... with args (missing args leave the placeholder).
std::string fmt(const char* tmpl, std::initializer_list<std::string> args);
inline std::string tr_fmt(Lang l, Str id, std::initializer_list<std::string> args) { return fmt(tr(l, id), args); }

}  // namespace ngb::overlay
