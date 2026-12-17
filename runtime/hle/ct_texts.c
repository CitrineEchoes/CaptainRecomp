// Captain Toad: the tutorials' texts for the controls in use (owner 2026-12-08, all controls and languages 2026-12-10).
// The game's tell of the touch screen, the handheld mode and a "TV mode"; this program is always docked and has no
// touch screen. So each tutorial says how it is done with what the player has in the hands: the mouse (the left click
// touches at the pointer, a drag with the right button turns the camera), a controller whose motion aims the cursor,
// one aiming with the right stick (ZL held), or the DualSense's touchpad (hle/input.c input_ct_aim).
//
// A text of ours is a list of pages. What the game already says right stays the game's, taken at run time from the
// player's own files in the language being played (its greeting, its notes, the sentences it has for the cursor); only
// the page on the controls is ours, in our own words with the words that language's version uses (owner: Spain's Spanish
// and Latin America's kept apart, the names as the game writes them). No sentence of the game's is kept in this file.
//
// How they reach the screen: the windows with pages (WindowMessage, AmiiboWindowMessage, GuideMessage) are given the
// whole text, so they count and turn our pages (captain_toad.c window_appear, guide_text_sync: until 2026-12-10 the
// first page was ours and the next ones the game's); any other text box through eui::TextBoxEx::doSetString_ (text_set).
// A string is matched to its label by its contents. The text font (MessageFont38) has only the letters the game's own
// texts use - no \u00e7, no \u00c9, few kanji, no icon for ZL: a new text must be checked against it.
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <uchar.h>

#include "../input_bind.h"
#include "../rt.h"
#include "../romfs_read.h"
#include "../settings.h"

// The font's icons, drawn by nvn/kbprompts.c for the controls in use
#define CLICK u"\ue121"  // (the console's picture: the left click with the keyboard's icons)
#define TP u"\ue121"     // (and the touchpad with the DualSense's, when it moves the cursor)
#define SCR u"\ue121"    // (and a finger after a touch on the screen - a handheld's, owner 2026-12-16)
#define RS u"\ue0c2"     // (the right stick; with the keyboard's icons the mouse's right button)
#define LS u"\ue0c0"
#define ZR u"\ue0a7"
#define ZL_CODE 0xF8F0   // (the font has no icon for it: with the Xbox / PlayStation icons the one nvn/kbprompts.c draws
                         // in U+E105's cell, with the Switch's its name on this controller written - L2, LT...)
#define ZL_NAME u"\uf8f0"

// the game's languages (LocalizedData's folders)
enum { EUes, USes, EUen, USen, EUfr, USfr, EUde, EUit, EUnl, JPja, NLANGS };
static const char *const k_langs[NLANGS] = {"EUes", "USes", "EUen", "USen", "EUfr", "USfr", "EUde", "EUit", "EUnl", "JPja"};

// A text's pages: the game's own (PAGE_1.. of the same label; SWAPPED: all of it, its A icon the left
// click), another label's text, or one of ours
enum {
    END, PAGE_1, PAGE_2, PAGE_3, PAGE_4, SWAPPED, THEIR_CURSOR,
    // ours: ALL_ any controls, M_ the mouse, P_ a controller, S_ the right stick aiming, T_ the touchpad, X_ the
    // touch screen
    ALL_FIND, M_AIM, M_WHEEL, M_LOOK, M_BOTHER, M_POINT, M_CATCH, M_BOOK,
    M_OPEN, P_AIM, P_CATCH, P_OPEN, P_BOOK, S_AIM, S_WHEEL, S_POINT,
    T_AIM, T_WHEEL, T_POINT, T_BOTHER, T_CATCH,
    M_WHEEL_TWO,  // (the mouse with two players: ZR held, circles - hle/input.c mouse_wheel_stick)
    X_AIM, X_WHEEL, X_BOTHER, X_POINT, X_CATCH, X_BOOK, X_OPEN,
    NPARTS
};
static const char16_t *const k_parts[NPARTS][NLANGS] = {
    [ALL_FIND] = {  // the hide-and-seek: the line on the opening and over the level (set once, so it must fit any controls)
        [EUes] = u"¡Encuentra a Toad Pixelado y atrápalo!",
        [USes] = u"¡Encuentra a Toad pixelado y atrápalo!",
        [EUen] = u"Track down Pixel Toad and catch him!",
        [USen] = u"Track down Pixel Toad and catch him!",
        [EUfr] = u"Attrapez Toad pixélisé dans sa cachette !",
        [USfr] = u"Attrapez Toad pixélisé dans sa cachette!",
        [EUde] = u"Finde Pixel-Toad und schnapp ihn dir!",
        [EUit] = u"Cattura il Toad Pixellato nel suo nascondiglio!",
        [EUnl] = u"Vang Pixel-Toad in zijn schuilplaats!",
        [JPja] = u"ドットキノピオを見つけて つかまえよう！",
    },
    [M_AIM] = {
        [EUes] = u"Mueve el ratón para apuntar.",
        [USes] = u"Mueve el ratón para apuntar.",
        [EUen] = u"Move the mouse to aim.",
        [USen] = u"Move the mouse to aim.",
        [EUfr] = u"Bougez la souris pour viser.",
        [USfr] = u"Bougez la souris pour viser.",
        [EUde] = u"Bewege die Maus, um zu zielen.",
        [EUit] = u"Muovi il mouse per mirare.",
        [EUnl] = u"Beweeg de muis om te richten.",
        [JPja] = u"マウスを動かして ねらってください",
    },
    [M_WHEEL] = {
        [EUes] = u"Mantén " CLICK u" sobre el volante manivela\ny arrastra para girarlo.",
        [USes] = u"Mantén " CLICK u" sobre la llave\ny arrastra para girarla.",
        [EUen] = u"Hold " CLICK u" on the Spinwheel\nand drag to turn it.",
        [USen] = u"Hold " CLICK u" on the wheel\nand drag to turn it.",
        [EUfr] = u"Maintenez " CLICK u" sur le virevolant\net bougez la souris pour le faire tourner.",
        [USfr] = u"Maintenez " CLICK u" sur le virevolant\net bougez la souris pour le faire tourner.",
        [EUde] = u"Halte " CLICK u" auf dem Drehrad gedrückt\nund ziehe, um es zu drehen.",
        [EUit] = u"Tieni premuto " CLICK u" sulla manopola\ne trascina per girarla.",
        [EUnl] = u"Houd " CLICK u" ingedrukt op het draaiwiel\nen sleep om eraan te draaien.",
        [JPja] = u"ハンドルをねらって " CLICK u" を押しながら\nマウスを動かして 回してください",
    },
    [M_WHEEL_TWO] = {  // (owner 2026-12-13: with two players the mouse turns it going round, not dragging)
        [EUes] = u"Mantén " CLICK u" sobre el volante manivela\ny haz círculos con el ratón para girarlo.",
        [USes] = u"Mantén " CLICK u" sobre la llave\ny haz círculos con el ratón para girarla.",
        [EUen] = u"Hold " CLICK u" on the Spinwheel\nand move the mouse in circles to turn it.",
        [USen] = u"Hold " CLICK u" on the wheel\nand move the mouse in circles to turn it.",
        [EUfr] = u"Maintenez " CLICK u" sur le virevolant\net faites des cercles avec la souris pour le faire tourner.",
        [USfr] = u"Maintenez " CLICK u" sur le virevolant\net faites des cercles avec la souris pour le faire tourner.",
        [EUde] = u"Halte " CLICK u" auf dem Drehrad gedrückt\nund bewege die Maus im Kreis, um es zu drehen.",
        [EUit] = u"Tieni premuto " CLICK u" sulla manopola\ne muovi il mouse in cerchio per girarla.",
        [EUnl] = u"Houd " CLICK u" ingedrukt op het draaiwiel\nen beweeg de muis in rondjes om eraan te draaien.",
        [JPja] = u"ハンドルをねらって " CLICK u" を押しながら\nマウスを ぐるぐる動かして 回してください",
    },
    [M_LOOK] = {
        [EUes] = u"Mantén " RS u" y arrastra\npara mirar alrededor.",
        [USes] = u"Mantén " RS u" y arrastra\npara mirar alrededor.",
        [EUen] = u"Hold " RS u" and drag\nto look around.",
        [USen] = u"Hold " RS u" and drag\nto look around.",
        [EUfr] = u"Maintenez " RS u" et bougez la souris\npour inspecter les alentours.",
        [USfr] = u"Maintenez " RS u" et bougez la souris\npour inspecter les alentours.",
        [EUde] = u"Halte " RS u" gedrückt und ziehe,\num dich umzusehen.",
        [EUit] = u"Tieni premuto " RS u" e trascina\nper guardarti intorno.",
        [EUnl] = u"Houd " RS u" ingedrukt en sleep\nom rond te kijken.",
        [JPja] = RS u" を押しながら\nマウスを動かして 見回す",
    },
    [M_BOTHER] = {
        [EUes] = u"Haz " CLICK u" sobre los enemigos para molestarlos\ny sobre ciertos objetos para moverlos.",
        [USes] = u"Haz " CLICK u" sobre los enemigos para molestarlos\ny sobre ciertos objetos para moverlos.",
        [EUen] = CLICK u" on enemies to hinder them\nand on objects to interact with them.",
        [USen] = CLICK u" on enemies to stop them in their tracks\nand on objects to move them.",
        [EUfr] = u"Cliquez avec " CLICK u" sur les ennemis pour leur faire\nobstacle et sur les objets pour interagir avec eux.",
        [USfr] = u"Cliquez avec " CLICK u" sur les ennemis pour leur faire\nobstacle et sur les objets pour interagir avec eux.",
        [EUde] = u"Klicke mit " CLICK u" auf Gegner, um sie zu behindern,\nund auf Objekte, um sie zu manipulieren.",
        [EUit] = u"Fai clic con " CLICK u" sui nemici per ostacolarli\ne sugli oggetti per interagire con l'ambiente.",
        [EUnl] = u"Klik met " CLICK u" op vijanden om ze tegen te houden\nen op objecten om ze te verplaatsen.",
        [JPja] = u"敵や しかけをねらって " CLICK u" を押す と\nじゃまをしたり 動かしたりできます",
    },
    [M_POINT] = {
        [EUes] = u"Señala un objeto con el ratón y haz " CLICK u".",
        [USes] = u"Señala un objeto con el ratón y haz " CLICK u".",
        [EUen] = u"Point at an object with the mouse and " CLICK u".",
        [USen] = u"Point at an object with the mouse and " CLICK u".",
        [EUfr] = u"Pointez un objet avec la souris et cliquez avec " CLICK u".",
        [USfr] = u"Pointez un objet avec la souris et cliquez avec " CLICK u".",
        [EUde] = u"Zeige mit der Maus auf ein Objekt\nund klicke mit " CLICK u".",
        [EUit] = u"Punta un oggetto con il mouse e fai clic con " CLICK u".",
        [EUnl] = u"Wijs met de muis een object aan en klik met " CLICK u".",
        [JPja] = u"マウスで しかけをねらって " CLICK u" を押す",
    },
    [M_CATCH] = {
        [EUes] = u"Cuando lo encuentres, haz " CLICK u" sobre él\npara atraparlo.",
        [USes] = u"Cuando lo encuentres, haz " CLICK u" sobre él\npara atraparlo.",
        [EUen] = u"When you spot him, " CLICK u" on him\nto catch him.",
        [USen] = u"When you spot him, " CLICK u" on him\nto catch him.",
        [EUfr] = u"Quand vous le voyez, cliquez sur lui\navec " CLICK u" pour l'attraper.",
        [USfr] = u"Quand vous le voyez, cliquez sur lui\navec " CLICK u" pour l'attraper.",
        [EUde] = u"Wenn du ihn siehst, klicke mit " CLICK u" auf ihn,\num ihn zu fangen.",
        [EUit] = u"Quando lo vedi, fai clic su di lui\ncon " CLICK u" per catturarlo.",
        [EUnl] = u"Als je hem ziet, klik dan met " CLICK u" op hem\nom hem te vangen.",
        [JPja] = u"見つけたら マウスでねらって\n" CLICK u" を押す と つかまえられます",
    },
    [M_BOOK] = {
        [EUes] = u"Haz " CLICK u" sobre una página para pasarla,\no sobre su borde para ir directamente a ella.",
        [USes] = u"Haz " CLICK u" sobre una página para pasarla,\no sobre su borde para ir directamente a ella.",
        [EUen] = CLICK u" on a page to turn it,\nor on its edge to jump straight to it.",
        [USen] = CLICK u" on a page to turn it,\nor on its edge to jump straight to it.",
        [EUfr] = u"Cliquez avec " CLICK u" sur une page pour la tourner,\nou sur son bord pour y aller directement.",
        [USfr] = u"Cliquez avec " CLICK u" sur une page pour la tourner,\nou sur son bord pour y aller directement.",
        [EUde] = u"Klicke mit " CLICK u" auf eine Seite, um zu blättern,\noder auf ihren Rand, um direkt zu ihr zu springen.",
        [EUit] = u"Fai clic con " CLICK u" su una pagina per voltarla,\no sul suo bordo per aprirla subito.",
        [EUnl] = u"Klik met " CLICK u" op een pagina om te bladeren, of op\nde rand ervan om er direct naartoe te springen.",
        [JPja] = CLICK u" で ページを めくれます\nページの端を押す と 一気に そのページへ進めます",
    },
    [M_OPEN] = {
        [EUes] = u"Para empezar, haz " CLICK u" sobre el icono\nde Toad Pixelado.",
        [USes] = u"Para empezar, haz " CLICK u" sobre el icono\nde Toad pixelado.",
        [EUen] = CLICK u" on the Pixel Toad icon to start.",
        [USen] = CLICK u" on the Pixel Toad button to start.",
        [EUfr] = u"Pour commencer, cliquez avec " CLICK u"\nsur l'icône de Toad pixélisé.",
        [USfr] = u"Pour commencer, cliquez avec " CLICK u"\nsur l'icône de Toad pixélisé.",
        [EUde] = u"Klicke mit " CLICK u" auf das Pixel-Toad-Symbol,\num loszulegen.",
        [EUit] = u"Per cominciare, fai clic con " CLICK u"\nsull'icona di Toad Pixellato.",
        [EUnl] = u"Klik met " CLICK u" op het pictogram\nvan Pixel-Toad om te beginnen.",
        [JPja] = u"ドットキノピオを " CLICK u" で押す と 遊べます",
    },
    [P_AIM] = {
        [EUes] = u"Inclina el mando para apuntar.",
        [USes] = u"Inclina el control para apuntar.",
        [EUen] = u"Tilt the controller to aim.",
        [USen] = u"Tilt the controller to aim.",
        [EUfr] = u"Inclinez la manette pour viser.",
        [USfr] = u"Inclinez la manette pour viser.",
        [EUde] = u"Neige den Controller, um zu zielen.",
        [EUit] = u"Inclina il controller per mirare.",
        [EUnl] = u"Beweeg de controller om te richten.",
        [JPja] = u"コントローラーをかたむけて ねらってください",
    },
    [P_CATCH] = {
        [EUes] = u"Cuando lo encuentres, lleva el cursor\nhasta él y pulsa " ZR u" para atraparlo.",
        [USes] = u"Cuando lo encuentres, lleva el cursor\nhasta él y oprime " ZR u" para atraparlo.",
        [EUen] = u"When you spot him, put the cursor on him\nand press " ZR u" to catch him.",
        [USen] = u"When you spot him, put the pointer on him\nand press " ZR u" to catch him.",
        [EUfr] = u"Quand vous le voyez, placez le curseur sur lui\net appuyez sur " ZR u" pour l'attraper.",
        [USfr] = u"Quand vous le voyez, placez le curseur sur lui\net appuyez sur " ZR u" pour l'attraper.",
        [EUde] = u"Wenn du ihn siehst, bewege den Zeiger auf ihn\nund drücke " ZR u", um ihn zu fangen.",
        [EUit] = u"Quando lo vedi, porta il cursore su di lui\ne premi " ZR u" per catturarlo.",
        [EUnl] = u"Als je hem ziet, zet dan de cursor op hem\nen druk op " ZR u" om hem te vangen.",
        [JPja] = u"見つけたら ポインターをあてて\n" ZR u" を押す と つかまえられます",
    },
    [P_OPEN] = {  // (no cursor in the book: ZR starts it)
        [EUes] = u"Para empezar, pulsa " ZR u".",
        [USes] = u"Para empezar, oprime " ZR u".",
        [EUen] = u"Press " ZR u" to start.",
        [USen] = u"Press " ZR u" to start.",
        [EUfr] = u"Pour commencer, appuyez sur " ZR u".",
        [USfr] = u"Pour commencer, appuyez sur " ZR u".",
        [EUde] = u"Drücke " ZR u", um loszulegen.",
        [EUit] = u"Per cominciare, premi " ZR u".",
        [EUnl] = u"Druk op " ZR u" om te beginnen.",
        [JPja] = ZR u" を押す と 遊べます",
    },
    [P_BOOK] = {  // (nor can its pages be touched: the stick turns them)
        [EUes] = u"Pasa las páginas del libro con " LS u".",
        [USes] = u"Pasa las páginas del libro con " LS u".",
        [EUen] = u"Turn the book's pages with " LS u".",
        [USen] = u"Turn the book's pages with " LS u".",
        [EUfr] = u"Tournez les pages du livre avec " LS u".",
        [USfr] = u"Tournez les pages du livre avec " LS u".",
        [EUde] = u"Mit " LS u" blätterst du durch die Seiten\ndes Episodenbands.",
        [EUit] = u"Volta le pagine del libro con " LS u".",
        [EUnl] = u"Blader door het boek met " LS u".",
        [JPja] = u"本のページは " LS u" で めくれます",
    },
    [S_AIM] = {
        [EUes] = u"Apunta con " RS u".",
        [USes] = u"Apunta con " RS u".",
        [EUen] = u"Aim with " RS u".",
        [USen] = u"Aim with " RS u".",
        [EUfr] = u"Visez avec " RS u".",
        [USfr] = u"Visez avec " RS u".",
        [EUde] = u"Ziele mit " RS u".",
        [EUit] = u"Mira con " RS u".",
        [EUnl] = u"Richt met " RS u".",
        [JPja] = RS u" で ねらってください",
    },
    [S_WHEEL] = {
        [EUes] = u"Mantén pulsado " ZR u" y gira " RS u".",
        [USes] = u"Mantén oprimido " ZR u" y gira " RS u".",
        [EUen] = u"Hold " ZR u" and turn " RS u".",
        [USen] = u"Hold " ZR u" and turn " RS u".",
        [EUfr] = u"Maintenez " ZR u" et faites tourner " RS u".",
        [USfr] = u"Maintenez " ZR u" et faites tourner " RS u".",
        [EUde] = u"Halte " ZR u" gedrückt und bewege " RS u" im Kreis.",
        [EUit] = u"Tieni premuto " ZR u" e gira " RS u".",
        [EUnl] = u"Houd " ZR u" ingedrukt en draai met " RS u".",
        [JPja] = ZR u" を押しながら " RS u" を回してください",
    },
    [S_POINT] = {
        [EUes] = u"Mantén pulsado " ZL_NAME u" y mueve " RS u" para llevar\nel cursor a un objeto. Luego pulsa " ZR u".",
        [USes] = u"Mantén oprimido " ZL_NAME u" y mueve " RS u" para llevar\nel cursor a un objeto. Luego oprime " ZR u".",
        [EUen] = u"Hold " ZL_NAME u" and move " RS u" to bring the cursor\nto an object, then press " ZR u".",
        [USen] = u"Hold " ZL_NAME u" and move " RS u" to bring the pointer\nto an object, then press " ZR u".",
        [EUfr] = u"Maintenez " ZL_NAME u" et bougez " RS u" pour placer\nle curseur sur un objet, puis appuyez sur " ZR u".",
        [USfr] = u"Maintenez " ZL_NAME u" et bougez " RS u" pour placer\nle curseur sur un objet, puis appuyez sur " ZR u".",
        [EUde] = u"Halte " ZL_NAME u" gedrückt und bewege mit " RS u" den Zeiger\nauf ein Objekt. Drücke dann " ZR u".",
        [EUit] = u"Tieni premuto " ZL_NAME u" e muovi " RS u" per portare\nil cursore su un oggetto, poi premi " ZR u".",
        [EUnl] = u"Houd " ZL_NAME u" ingedrukt en zet met " RS u" de cursor\nop een object. Druk dan op " ZR u".",
        [JPja] = ZL_NAME u" を押しながら " RS u" で ポインターを動かし\nしかけにあてて " ZR u" を押す",
    },
    [T_AIM] = {
        [EUes] = u"Desliza el dedo por " TP u" para apuntar.",
        [USes] = u"Desliza el dedo por " TP u" para apuntar.",
        [EUen] = u"Slide a finger on " TP u" to aim.",
        [USen] = u"Slide a finger on " TP u" to aim.",
        [EUfr] = u"Glissez un doigt sur " TP u" pour viser.",
        [USfr] = u"Glissez un doigt sur " TP u" pour viser.",
        [EUde] = u"Streiche mit dem Finger über " TP u", um zu zielen.",
        [EUit] = u"Scorri il dito su " TP u" per mirare.",
        [EUnl] = u"Veeg met je vinger over " TP u" om te richten.",
        [JPja] = TP u" を ゆびでなぞって ねらってください",
    },
    [T_WHEEL] = {
        [EUes] = u"Con el cursor sobre el volante manivela, mantén\npulsado " ZR u" y desliza el dedo por " TP u".",
        [USes] = u"Con el cursor sobre la llave, mantén oprimido\n" ZR u" y desliza el dedo por " TP u".",
        [EUen] = u"With the cursor on the Spinwheel, hold " ZR u"\nand slide a finger on " TP u".",
        [USen] = u"With the pointer on the wheel, hold " ZR u"\nand slide a finger on " TP u".",
        [EUfr] = u"Placez le curseur sur le virevolant, maintenez " ZR u"\net glissez un doigt sur " TP u".",
        [USfr] = u"Placez le curseur sur le virevolant, maintenez " ZR u"\net glissez un doigt sur " TP u".",
        [EUde] = u"Bewege den Zeiger auf das Drehrad, halte " ZR u"\ngedrückt und streiche über " TP u".",
        [EUit] = u"Con il cursore sulla manopola, tieni premuto " ZR u"\ne scorri il dito su " TP u".",
        [EUnl] = u"Zet de cursor op het draaiwiel, houd " ZR u" ingedrukt\nen veeg met je vinger over " TP u".",
        [JPja] = u"ハンドルに ポインターをあてて " ZR u" を押しながら\n" TP u" を ゆびでなぞってください",
    },
    [T_POINT] = {
        [EUes] = u"Desliza el dedo por " TP u" para llevar el cursor\na un objeto y pulsa " TP u" o " ZR u".",
        [USes] = u"Desliza el dedo por " TP u" para llevar el cursor\na un objeto y oprime " TP u" o " ZR u".",
        [EUen] = u"Slide a finger on " TP u" to bring the cursor\nto an object, then press " TP u" or " ZR u".",
        [USen] = u"Slide a finger on " TP u" to bring the pointer\nto an object, then press " TP u" or " ZR u".",
        [EUfr] = u"Glissez un doigt sur " TP u" pour placer le curseur\nsur un objet, puis appuyez sur " TP u" ou " ZR u".",
        [USfr] = u"Glissez un doigt sur " TP u" pour placer le curseur\nsur un objet, puis appuyez sur " TP u" ou " ZR u".",
        [EUde] = u"Streiche über " TP u", um den Zeiger auf ein Objekt\nzu bewegen, und drücke " TP u" oder " ZR u".",
        [EUit] = u"Scorri il dito su " TP u" per portare il cursore\nsu un oggetto, poi premi " TP u" o " ZR u".",
        [EUnl] = u"Veeg over " TP u" om de cursor op een object\nte zetten en druk dan op " TP u" of " ZR u".",
        [JPja] = TP u" を ゆびでなぞって しかけに ポインターをあて\n" TP u" か " ZR u" を押す",
    },
    [T_BOTHER] = {
        [EUes] = u"Lleva el cursor con " TP u" y púlsalo para molestar\na los enemigos y mover ciertos objetos.",
        [USes] = u"Lleva el cursor con " TP u" y oprímelo para molestar\na los enemigos y mover ciertos objetos.",
        [EUen] = u"Move the cursor with " TP u" and press it on enemies\nto hinder them or on objects to interact with them.",
        [USen] = u"Move the pointer with " TP u" and press it to move\nobjects and stop enemies in their tracks.",
        [EUfr] = u"Déplacez le curseur avec " TP u" et appuyez dessus pour\ngêner les ennemis et interagir avec des objets.",
        [USfr] = u"Déplacez le curseur avec " TP u" et appuyez dessus pour\nnuire aux ennemis et interagir avec des objets.",
        [EUde] = u"Bewege den Zeiger mit " TP u" und drücke darauf, um\nGegner zu behindern oder Objekte zu manipulieren.",
        [EUit] = u"Muovi il cursore con " TP u" e premilo per ostacolare\ni nemici e interagire con l'ambiente.",
        [EUnl] = u"Beweeg de cursor met " TP u" en druk erop om vijanden\ntegen te houden en objecten te verplaatsen.",
        [JPja] = TP u" で ポインターをあてて 押しこむ と\n敵のじゃまをしたり しかけを動かしたりできます",
    },
    [T_CATCH] = {
        [EUes] = u"Cuando lo encuentres, lleva el cursor hasta él\ncon " TP u" y púlsalo para atraparlo.",
        [USes] = u"Cuando lo encuentres, lleva el cursor hasta él\ncon " TP u" y oprímelo para atraparlo.",
        [EUen] = u"When you spot him, put the cursor on him\nwith " TP u" and press it to catch him.",
        [USen] = u"When you spot him, put the pointer on him\nwith " TP u" and press it to catch him.",
        [EUfr] = u"Quand vous le voyez, placez le curseur sur lui\navec " TP u" et appuyez dessus pour l'attraper.",
        [USfr] = u"Quand vous le voyez, placez le curseur sur lui\navec " TP u" et appuyez dessus pour l'attraper.",
        [EUde] = u"Wenn du ihn siehst, bewege den Zeiger mit " TP u"\nauf ihn und drücke darauf, um ihn zu fangen.",
        [EUit] = u"Quando lo vedi, porta il cursore su di lui\ncon " TP u" e premilo per catturarlo.",
        [EUnl] = u"Als je hem ziet, zet dan met " TP u" de cursor op hem\nen druk erop om hem te vangen.",
        [JPja] = u"見つけたら " TP u" で ポインターをあてて\n押しこむ と つかまえられます",
    },

    // The touch screen (owner 2026-12-16, a Legion Go 2): a touch is the mouse's left click where the finger is
    [X_AIM] = {
        [EUes] = u"Desliza " SCR u" por la pantalla para apuntar.",
        [USes] = u"Desliza " SCR u" por la pantalla para apuntar.",
        [EUen] = u"Slide " SCR u" across the screen to aim.",
        [USen] = u"Slide " SCR u" across the screen to aim.",
        [EUfr] = u"Glissez " SCR u" sur l'écran pour viser.",
        [USfr] = u"Glissez " SCR u" sur l'écran pour viser.",
        [EUde] = u"Streiche mit " SCR u" über den Bildschirm, um zu zielen.",
        [EUit] = u"Scorri " SCR u" sullo schermo per mirare.",
        [EUnl] = u"Veeg met " SCR u" over het scherm om te richten.",
        [JPja] = SCR u" で がめんを なぞって ねらってください",
    },
    [X_WHEEL] = {
        [EUes] = u"Pon " SCR u" sobre el volante manivela\ny arrastra para girarlo.",
        [USes] = u"Pon " SCR u" sobre la llave\ny arrastra para girarla.",
        [EUen] = u"Put " SCR u" on the Spinwheel\nand drag to turn it.",
        [USen] = u"Put " SCR u" on the wheel\nand drag to turn it.",
        [EUfr] = u"Posez " SCR u" sur le virevolant\net faites glisser pour le faire tourner.",
        [USfr] = u"Posez " SCR u" sur le virevolant\net faites glisser pour le faire tourner.",
        [EUde] = u"Lege " SCR u" auf das Drehrad\nund ziehe, um es zu drehen.",
        [EUit] = u"Appoggia " SCR u" sulla manopola\ne trascina per girarla.",
        [EUnl] = u"Leg " SCR u" op het draaiwiel\nen sleep om eraan te draaien.",
        [JPja] = u"ハンドルを " SCR u" で おさえて\nなぞって 回してください",
    },
    [X_BOTHER] = {
        [EUes] = u"Toca a los enemigos con " SCR u" para molestarlos\ny ciertos objetos para moverlos.",
        [USes] = u"Toca a los enemigos con " SCR u" para molestarlos\ny ciertos objetos para moverlos.",
        [EUen] = u"Touch enemies with " SCR u" to hinder them\nand objects to interact with them.",
        [USen] = u"Touch enemies with " SCR u" to stop them in their tracks\nand objects to move them.",
        [EUfr] = u"Touchez les ennemis avec " SCR u" pour leur faire\nobstacle et les objets pour interagir avec eux.",
        [USfr] = u"Touchez les ennemis avec " SCR u" pour leur faire\nobstacle et les objets pour interagir avec eux.",
        [EUde] = u"Tippe Gegner mit " SCR u" an, um sie zu behindern,\nund Objekte, um sie zu manipulieren.",
        [EUit] = u"Tocca i nemici con " SCR u" per ostacolarli\ne gli oggetti per interagire con l'ambiente.",
        [EUnl] = u"Tik met " SCR u" op vijanden om ze tegen te houden\nen op objecten om ze te verplaatsen.",
        [JPja] = u"敵や しかけに " SCR u" で さわる と\nじゃまをしたり 動かしたりできます",
    },
    [X_POINT] = {
        [EUes] = u"Toca un objeto con " SCR u".",
        [USes] = u"Toca un objeto con " SCR u".",
        [EUen] = u"Touch an object with " SCR u".",
        [USen] = u"Touch an object with " SCR u".",
        [EUfr] = u"Touchez un objet avec " SCR u".",
        [USfr] = u"Touchez un objet avec " SCR u".",
        [EUde] = u"Tippe mit " SCR u" ein Objekt an.",
        [EUit] = u"Tocca un oggetto con " SCR u".",
        [EUnl] = u"Tik met " SCR u" op een object.",
        [JPja] = u"しかけに " SCR u" で さわる",
    },
    [X_CATCH] = {
        [EUes] = u"Cuando lo encuentres, toca encima de él\ncon " SCR u" para atraparlo.",
        [USes] = u"Cuando lo encuentres, toca encima de él\ncon " SCR u" para atraparlo.",
        [EUen] = u"When you spot him, touch him\nwith " SCR u" to catch him.",
        [USen] = u"When you spot him, touch him\nwith " SCR u" to catch him.",
        [EUfr] = u"Quand vous le voyez, touchez-le\navec " SCR u" pour l'attraper.",
        [USfr] = u"Quand vous le voyez, touchez-le\navec " SCR u" pour l'attraper.",
        [EUde] = u"Wenn du ihn siehst, tippe ihn mit " SCR u" an,\num ihn zu fangen.",
        [EUit] = u"Quando lo vedi, toccalo\ncon " SCR u" per catturarlo.",
        [EUnl] = u"Als je hem ziet, tik dan met " SCR u" op hem\nom hem te vangen.",
        [JPja] = u"見つけたら " SCR u" で さわる と\nつかまえられます",
    },
    [X_BOOK] = {
        [EUes] = u"Toca una página con " SCR u" para pasarla,\no su borde para ir directamente a ella.",
        [USes] = u"Toca una página con " SCR u" para pasarla,\no su borde para ir directamente a ella.",
        [EUen] = u"Touch a page with " SCR u" to turn it,\nor its edge to jump straight to it.",
        [USen] = u"Touch a page with " SCR u" to turn it,\nor its edge to jump straight to it.",
        [EUfr] = u"Touchez une page avec " SCR u" pour la tourner,\nou son bord pour y aller directement.",
        [USfr] = u"Touchez une page avec " SCR u" pour la tourner,\nou son bord pour y aller directement.",
        [EUde] = u"Tippe mit " SCR u" eine Seite an, um zu blättern,\noder ihren Rand, um direkt zu ihr zu springen.",
        [EUit] = u"Tocca una pagina con " SCR u" per voltarla,\no il suo bordo per aprirla subito.",
        [EUnl] = u"Tik met " SCR u" op een pagina om te bladeren, of op\nde rand ervan om er direct naartoe te springen.",
        [JPja] = SCR u" で ページに さわる と めくれます\nページの端に さわる と 一気に そのページへ進めます",
    },
    [X_OPEN] = {
        [EUes] = u"Para empezar, toca con " SCR u" el icono\nde Toad Pixelado.",
        [USes] = u"Para empezar, toca con " SCR u" el icono\nde Toad pixelado.",
        [EUen] = u"Touch the Pixel Toad icon with " SCR u" to start.",
        [USen] = u"Touch the Pixel Toad button with " SCR u" to start.",
        [EUfr] = u"Pour commencer, touchez avec " SCR u"\nl'icône de Toad pixélisé.",
        [USfr] = u"Pour commencer, touchez avec " SCR u"\nl'icône de Toad pixélisé.",
        [EUde] = u"Tippe mit " SCR u" auf das Pixel-Toad-Symbol,\num loszulegen.",
        [EUit] = u"Per cominciare, tocca con " SCR u"\nl'icona di Toad Pixellato.",
        [EUnl] = u"Tik met " SCR u" op het pictogram\nvan Pixel-Toad om te beginnen.",
        [JPja] = u"ドットキノピオに " SCR u" で さわる と 遊べます",
    },
};

enum { MODE_MOUSE, MODE_MOTION, MODE_STICK, MODE_TOUCHPAD, MODE_SCREEN, NMODES };
typedef struct { const char *arc, *msbt, *label; uint8_t pages[NMODES][4]; } Ours;  // (no pages: the game's text)
static const Ours k_ours[] = {
#define SAME(...) {__VA_ARGS__}, {__VA_ARGS__}, {__VA_ARGS__}, {__VA_ARGS__}, {__VA_ARGS__}
#define BOTHER {M_BOTHER}, {THEIR_CURSOR}, {THEIR_CURSOR}, {T_BOTHER}, {X_BOTHER}
#define AIM {M_AIM}, {P_AIM}, {S_AIM}, {T_AIM}, {X_AIM}
#define TIP {PAGE_1, M_BOTHER}, {PAGE_1, THEIR_CURSOR}, {PAGE_1, THEIR_CURSOR}, {PAGE_1, T_BOTHER}, {PAGE_1, X_BOTHER}
    // (this one first: the sentence others take, THEIR_CURSOR)
    {"SystemMessage", "GuideMessage", "GuideMessage_TouchReminder_DualJoy", {{M_BOTHER}, {END}, {END}, {T_BOTHER}, {X_BOTHER}}},
    {"SystemMessage", "GuideMessage", "TouchRotatePanelGuide_Tabletop", {{M_WHEEL}, {S_WHEEL}, {S_WHEEL}, {T_WHEEL}, {X_WHEEL}}},
    {"SystemMessage", "GuideMessage", "TouchRotatePanelGuide", {{M_WHEEL}, {S_WHEEL}, {S_WHEEL}, {T_WHEEL}, {X_WHEEL}}},
    {"SystemMessage", "GuideMessage", "GuideMessage_TouchReminder", {BOTHER}},
    {"SystemMessage", "GuideMessage", "TouchHandheld", {BOTHER}},
    {"SystemMessage", "GuideMessage", "TruckRide", {AIM}},
    {"SystemMessage", "GuideMessage", "LauncherNormalGuide", {AIM}},
    {"LayoutMessage", "WindowConfirmGyro", "WindowConfirmGyro_GyroControl1", {AIM}},
    {"SystemMessage", "GuideMessage", "SubjectiveGuideA", {{SWAPPED}}},
    {"SystemMessage", "GuideMessage", "SubjectiveBazookaGuideA", {{SWAPPED}}},
    {"SystemMessage", "GuideMessage", "CameraNormal", {{M_LOOK}}},
    {"SystemMessage", "GuideMessage", "CameraTutorial", {{M_LOOK}}},
    {"SystemMessage", "GuideMessage", "CameraTrickArt", {{M_LOOK}}},
    // (its second page: re-centring the cursor - the mouse's is under the pointer, owner 2026-12-08)
    {"SystemMessage", "GuideMessage", "TouchPointer", {{M_POINT}, {END}, {S_POINT, PAGE_2}, {T_POINT, PAGE_2}, {X_POINT}}},
    {"SystemMessage", "WindowMessage", "ShowTutorial2", {TIP}},
    {"SystemMessage", "WindowMessage", "ShowTouchControls", {TIP}},
    {"SystemMessage", "WindowMessage", "ShowTouchControls_2PJ", {TIP}},
    {"SystemMessage", "WindowMessage", "ShowTouchPage", {{PAGE_1, M_BOOK}, {PAGE_1, P_BOOK}, {PAGE_1, P_BOOK}, {PAGE_1, P_BOOK}, {PAGE_1, X_BOOK}}},
    {"SystemMessage", "WindowMessage", "OpenPixelToad", {{PAGE_1, M_OPEN}, {PAGE_1, P_OPEN}, {PAGE_1, P_OPEN}, {PAGE_1, P_OPEN}, {PAGE_1, X_OPEN}}},
    {"SystemMessage", "Amiibo", "AmiiboHideAndSeekTutorial",
     {{PAGE_1, M_CATCH, PAGE_4}, {PAGE_1, P_CATCH, PAGE_4}, {PAGE_1, P_CATCH, PAGE_4}, {PAGE_1, T_CATCH, PAGE_4}, {PAGE_1, X_CATCH, PAGE_4}}},
    {"SystemMessage", "Amiibo", "AmiiboHideAndSeekTutorial_2P",
     {{PAGE_1, M_CATCH, PAGE_3}, {PAGE_1, P_CATCH, PAGE_3}, {PAGE_1, P_CATCH, PAGE_3}, {PAGE_1, T_CATCH, PAGE_3}, {PAGE_1, X_CATCH, PAGE_3}}},
    {"SystemMessage", "Amiibo", "AmiiboGuideMessage", {SAME(ALL_FIND)}},
    {"SystemMessage", "Amiibo", "WipeStart_Amiibo", {SAME(ALL_FIND)}},
};
#define NOURS (int)(sizeof k_ours / sizeof *k_ours)

// Texts changed with any icons, in every language: the title menu's VR button opens the options menu (owner
// 2026-12-09, hle/captain_toad.c vr_to_menu) - its label says so. Our own words, in each language's capitals or not
// as its other buttons are; a language not listed: English.
typedef struct { const char *arc, *msbt, *label; struct { const char *dir; const char16_t *text; } by[12]; } Always;
static const Always k_always[] = {
    {"LayoutMessage", "SeasonSelect", "SeasonSelect_ButtonVR",
     {{"USes", u"OPCIONES"}, {"EUes", u"OPCIONES"}, {"USen", u"OPTIONS"}, {"EUen", u"OPTIONS"}, {"USfr", u"OPTIONS"},
      {"EUfr", u"Options"}, {"EUde", u"Optionen"}, {"EUit", u"OPZIONI"}, {"EUnl", u"Opties"},
      {"JPja", u"\u30AA\u30D7\u30B7\u30E7\u30F3"}}},
};
#define NALWAYS (int)(sizeof k_always / sizeof *k_always)

// text: the game's (its end's 0 included; the tags' 0s are not the end); made: ours for each mode, put together once
// (kept for good: the windows hold them)
// (made[NMODES]: the mouse's with two players - MOUSE_TWO)
#define MOUSE_TWO NMODES
typedef struct { uint64_t hash; uint16_t ours, lang; char16_t *text; char16_t *made[NMODES + 1]; int zl; } Known;
static Known *g_known;
static int g_nknown, g_state;  // (0 not read yet, 1 read)
// The language being played (captain_toad.c: al::getLanguageString; -1 not known): some sentences are the same in two
// of them - Spain's Spanish and Latin America's - and ours for them are not
static int g_lang = -1;
void ct_texts_language(const char *name) {
    for (int l = 0; l < NLANGS; l++)
        if (!strncmp(name, k_langs[l], 5)) { g_lang = l; return; }
    g_lang = -1;
}

static void load(void);
// (to the end: a 0 outside a tag. A tag - 0x0E, group, type, its parameters' size in bytes, the parameters - holds
// 0s: stopping at the first one, every text beginning with a tag (a colour) had the same hash - the book's challenge
// line took the Pixel Toad text, owner 2026-12-08)
static uint64_t hash16(const uint16_t *s, size_t n) {
    uint64_t h = 1469598103934665603ull;
    for (size_t i = 0; i < n && s[i];) {
        size_t k = s[i] == 0x0E && i + 3 < n ? 4 + s[i + 3] / 2u : 1;
        for (size_t j = 0; j < k && i < n; j++, i++) h = (h ^ s[i]) * 1099511628211ull;
    }
    return h;
}
static uint16_t r16(const uint8_t *p, bool le) { return le ? (uint16_t)(p[0] | p[1] << 8) : (uint16_t)(p[0] << 8 | p[1]); }
static uint32_t r32(const uint8_t *p, bool le) {
    return le ? p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24 : (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3];
}

// the units a character or a tag (0x0E, group, type, its parameters' bytes, the parameters) takes
static size_t unit_len(const char16_t *s) { return s[0] == 0x0E ? 4 + s[3] / 2u : 1; }
static size_t text_len(const char16_t *s) {
    size_t n = 0;
    while (s[n]) n += unit_len(s + n);
    return n;
}

// label's text in an MSBT (LBL1: hash buckets of names and their indexes; TXT2: the texts, UTF-16): its hash, 0 none,
// and a copy of it
static uint64_t msbt_text(const uint8_t *d, size_t n, const char *label, char16_t **copy) {
    if (n < 0x20 || memcmp(d, "MsgStdBn", 8)) return 0;
    bool le = d[8] == 0xFF && d[9] == 0xFE;
    unsigned sections = r16(d + 0x0e, le);
    long index = -1;
    size_t p = 0x20, lab = strlen(label);
    const uint8_t *txt = NULL;
    size_t txt_n = 0;
    for (unsigned s = 0; s < sections && p + 16 <= n; s++) {
        uint32_t sz = r32(d + p + 4, le);
        const uint8_t *b = d + p + 16;
        if (p + 16 + sz > n) break;
        if (!memcmp(d + p, "LBL1", 4) && sz >= 4) {
            uint32_t buckets = r32(b, le);
            for (uint32_t k = 0; k < buckets && 4 + k * 8 + 8 <= sz && index < 0; k++) {
                uint32_t cnt = r32(b + 4 + k * 8, le), o = r32(b + 8 + k * 8, le);
                for (uint32_t j = 0; j < cnt && o < sz; j++) {
                    unsigned l = b[o];
                    if (o + 1 + l + 4 > sz) break;
                    if (l == lab && !memcmp(b + o + 1, label, l)) { index = (long)r32(b + o + 1 + l, le); break; }
                    o += 1 + l + 4;
                }
            }
        }
        if (!memcmp(d + p, "TXT2", 4)) txt = b, txt_n = sz;
        p = (p + 16 + sz + 15) & ~(size_t)15;
    }
    if (index < 0 || !txt || txt_n < 4 || (uint32_t)index >= r32(txt, le)) return 0;
    uint32_t count = r32(txt, le), o = r32(txt + 4 + index * 4, le);
    uint32_t end = (uint32_t)index + 1 < count ? r32(txt + 8 + index * 4, le) : (uint32_t)txt_n;
    if (o >= end || end > txt_n || !le) return 0;  // (the game's files are little-endian)
    *copy = calloc((end - o) / 2 + 4, sizeof **copy);  // (0s after it: a tag cut short reads those)
    if (!*copy) return 0;
    memcpy(*copy, txt + o, (end - o) / 2 * 2);
    return hash16((const uint16_t *)*copy, (end - o) / 2);
}

static void load(void) {
    g_state = 1;
    char image[2048] = "extracted/romfs.bin";
    if (g_romfs_dir) {
        const char *slash = strrchr(g_romfs_dir, '/'), *back = strrchr(g_romfs_dir, '\\');
        if (back && (!slash || back > slash)) slash = back;
        if (slash) snprintf(image, sizeof image, "%.*s/romfs.bin", (int)(slash - g_romfs_dir), g_romfs_dir);
    }
    g_known = calloc((size_t)(NOURS + NALWAYS) * NLANGS, sizeof *g_known);
    if (!g_known) return;
    static const char *const arcs[] = {"SystemMessage", "LayoutMessage"};
    for (int l = 0; l < NLANGS; l++)
        for (int a = 0; a < 2; a++) {
            char path[128], host[2300];
            snprintf(path, sizeof path, "LocalizedData/%s/MessageData/%s.szs", k_langs[l], arcs[a]);
            size_t n = 0, dn = 0;
            uint8_t *raw = NULL;
            if (g_romfs_dir) {  // (a folder install: the file itself; else the RomFS image)
                snprintf(host, sizeof host, "%s/%s", g_romfs_dir, path);
                FILE *f = fopen(host, "rb");
                if (f) {
                    fseek(f, 0, SEEK_END);
                    long len = ftell(f);
                    fseek(f, 0, SEEK_SET);
                    raw = len > 0 ? malloc((size_t)len) : NULL;
                    if (raw && fread(raw, 1, (size_t)len, f) != (size_t)len) free(raw), raw = NULL;
                    n = raw ? (size_t)len : 0;
                    fclose(f);
                }
            }
            if (!raw) raw = romfs_read_file(image, path, &n);
            if (!raw) continue;
            uint8_t *d = yaz0_decode(raw, n, &dn);
            const uint8_t *arc = d ? d : raw;
            size_t an = d ? dn : n;
            for (int o = 0; o < NOURS; o++) {
                if (strcmp(k_ours[o].arc, arcs[a])) continue;
                char name[64];
                size_t mn = 0;
                snprintf(name, sizeof name, "%s.msbt", k_ours[o].msbt);
                const uint8_t *m = sarc_find(arc, an, name, &mn);
                char16_t *t = NULL;
                uint64_t h = m ? msbt_text(m, mn, k_ours[o].label, &t) : 0;
                if (h) g_known[g_nknown++] = (Known){h, (uint16_t)o, (uint16_t)l, t, {NULL}};
            }
            for (int o = 0; o < NALWAYS; o++) {  // (k_always: ours numbered NOURS + o)
                if (strcmp(k_always[o].arc, arcs[a])) continue;
                char name[64];
                size_t mn = 0;
                snprintf(name, sizeof name, "%s.msbt", k_always[o].msbt);
                const uint8_t *m = sarc_find(arc, an, name, &mn);
                char16_t *t = NULL;
                uint64_t h = m ? msbt_text(m, mn, k_always[o].label, &t) : 0;
                if (h) g_known[g_nknown++] = (Known){h, (uint16_t)(NOURS + o), (uint16_t)l, t, {NULL}};
            }
            free(d);
            free(raw);
        }
    LOG("[texts] the tutorials: %d of the game's texts known (%d labels)\n", g_nknown, NOURS);
}

// A page break: the messages' own tag (group 0, type 4, no parameters), as the game's texts split their pages
static const char16_t k_break[4] = {0x0E, 0, 4, 0};
static bool is_break(const char16_t *s) { return s[0] == 0x0E && s[1] == 0 && s[2] == 4; }

// Page p (from 0) of a game's text: its start and length, without the line breaks around it
static const char16_t *page_of(const char16_t *s, int p, size_t *n) {
    for (; p > 0 && *s; s += unit_len(s)) p -= is_break(s);
    if (p > 0) return NULL;
    while (*s == '\n') s++;
    size_t k = 0;
    while (s[k] && !is_break(s + k)) k += unit_len(s + k);
    while (k && s[k - 1] == '\n') k--;
    *n = k;
    return s;
}

// The game's text of k_ours[o] in this language
static const char16_t *game_text(int o, int lang) {
    for (int i = 0; i < g_nknown; i++)
        if (g_known[i].ours == o && g_known[i].lang == lang) return g_known[i].text;
    return NULL;
}

// Ours for a known text and these controls, put together from its pages (NULL: the game's stays)
static const char16_t *make(Known *k, int mode) {
    const uint8_t *pages = k_ours[k->ours].pages[mode == MOUSE_TWO ? MODE_MOUSE : mode];
    extern int kbprompts_resolved(void);
    // (ZL's name, in the right stick's texts: again when the controller or its binding changes)
    int st = kbprompts_resolved(), zl = mode == MODE_STICK ? 1 + bind_prompt_host(BIND_ZL) * 8 + st : 0;
    if (!pages[0] || (k->made[mode] && (!zl || k->zl == zl))) return k->made[mode];
    char16_t buf[1024];
    size_t n = 0;
    for (int i = 0; i < 4 && pages[i]; i++) {
        const char16_t *s = NULL;
        size_t len = 0;
        if (pages[i] <= PAGE_4) s = page_of(k->text, pages[i] - PAGE_1, &len);
        else {
            int part = mode == MOUSE_TWO && pages[i] == M_WHEEL ? M_WHEEL_TWO : pages[i];
            s = part == SWAPPED ? k->text : part == THEIR_CURSOR ? game_text(0, k->lang) : k_parts[part][k->lang];
            len = s ? text_len(s) : 0;
        }
        if (!s || !len || n + len + 64 > sizeof buf / sizeof *buf) return NULL;  // (a page not there: all the game's)
        if (i) memcpy(buf + n, k_break, sizeof k_break), n += 4;
        for (size_t j = 0; j < len; j++) {
            if (s[j] == ZL_CODE && (st == PROMPTS_XBOX || st == PROMPTS_PLAYSTATION)) buf[n++] = 0xE105;
            else if (s[j] == ZL_CODE) {
                const char *name = bind_pad_label(bind_prompt_host(BIND_ZL), st == PROMPTS_XBOX ? 1 : st == PROMPTS_PLAYSTATION ? 2 : 0);
                for (int c = 0; name[c] && c < 24; c++) buf[n++] = (char16_t)name[c];
            } else buf[n++] = pages[i] == SWAPPED && s[j] == 0xE0A0 ? 0xE121 : s[j];
        }
    }
    buf[n++] = 0;
    char16_t *t = malloc(n * sizeof *t);
    if (t) memcpy(t, buf, n * sizeof *t);
    if (zl) k->zl = zl;
    return k->made[mode] = t;
}

// The controls the texts are for now: player 1's, or player 2's while the tutorial shows theirs (captain_toad.c
// ct_text_player: with two players on different devices it goes from one to the other - owner 2026-12-13)
static int text_mode(void) {
    extern int kbprompts_resolved(void), input_ct_aim(void), input_p2_aim(void), ct_text_player(void);
    extern bool ct_two_players(void);
    const int player = ct_text_player();
    int st = kbprompts_resolved(), aim = player ? input_p2_aim() : input_ct_aim();
    extern bool kbprompts_touch(void);
    if (!player && kbprompts_touch()) return MODE_SCREEN;  // (the touch screen used last: hle/input.c note_pointer)
    if (st == PROMPTS_KEYBOARD) return ct_two_players() ? MOUSE_TWO : MODE_MOUSE;
    // (the touchpad's picture is the DualSense's: with other icons chosen, the sentences with the cursor and ZR)
    return aim == 1 ? MODE_STICK : aim == 2 && st == PROMPTS_PLAYSTATION ? MODE_TOUCHPAD : MODE_MOTION;
}

// The pages of a text (captain_toad.c: GuideMessage counts them itself only in the game's)
int ct_text_pages(const uint16_t *s) {
    int n = 1;
    for (; *s; s += unit_len((const char16_t *)s)) n += is_break((const char16_t *)s);
    return n;
}

// The assist mode (owner 2026-12-14): a tutorial about the cursor - touching, the wheel, aiming the minecart or the
// cannon, catching Pixel Toad - is player 2's alone there (player 1 has no cursor): it shows player 2's controls and
// doesn't take turns (captain_toad.c guide_text_sync). Looking around (both turn the camera) and the book (player 1's)
// take turns as before.
bool ct_text_cursor_only(const uint16_t *s) {
    static const char *const cursor[] = {
        "GuideMessage_TouchReminder_DualJoy", "TouchRotatePanelGuide_Tabletop", "TouchRotatePanelGuide",
        "GuideMessage_TouchReminder", "TouchHandheld", "TruckRide", "LauncherNormalGuide", "WindowConfirmGyro_GyroControl1",
        "SubjectiveGuideA", "SubjectiveBazookaGuideA", "TouchPointer", "ShowTutorial2", "ShowTouchControls",
        "ShowTouchControls_2PJ", "AmiiboHideAndSeekTutorial", "AmiiboHideAndSeekTutorial_2P"};
    if (!s) return false;
    if (!g_state) load();
    uint64_t h = hash16(s, 0x4000);
    for (int i = 0; i < g_nknown; i++) {
        if (g_known[i].hash != h || g_known[i].ours >= NOURS) continue;
        for (size_t k = 0; k < sizeof cursor / sizeof *cursor; k++)
            if (!strcmp(k_ours[g_known[i].ours].label, cursor[k])) return true;
        return false;
    }
    return false;
}

// The text box's string s (n characters at most): ours instead (true), or the game's
bool ct_text_for_controls(const uint16_t *s, size_t n, const uint16_t **out, size_t *out_n) {
    static int log_all = -1;
    if (log_all < 0) log_all = getenv("CTOAD_LOG_TEXTS") != NULL;
    if (!s) return false;
    if (!g_state) load();
    uint64_t h = hash16(s, n);
    for (int i = 0; i < g_nknown; i++) {  // (k_always: with any icons)
        if (g_known[i].hash != h || g_known[i].ours < NOURS || (g_lang >= 0 && g_known[i].lang != g_lang)) continue;
        const Always *a = &k_always[g_known[i].ours - NOURS];
        const char16_t *t = u"OPTIONS";
        for (int k = 0; k < 12 && a->by[k].dir; k++)
            if (!strcmp(a->by[k].dir, k_langs[g_known[i].lang])) t = a->by[k].text;
        static int nlog;
        if (nlog++ < 4) LOG("[texts] %s (%s): ours\n", a->label, k_langs[g_known[i].lang]);
        size_t len = 0;
        while (t[len]) len++;
        *out = (const uint16_t *)t, *out_n = len;
        return true;
    }
    int mode = text_mode();
    for (int i = 0; i < g_nknown; i++) {
        if (g_known[i].hash != h || g_known[i].ours >= NOURS || (g_lang >= 0 && g_known[i].lang != g_lang)) continue;
        const char16_t *t = make(&g_known[i], mode);
        static uint64_t logged[64];
        bool seen = false;
        for (int k = 0; k < 64 && logged[k] && !seen; k++) seen = logged[k] == (h ^ (uint64_t)mode);
        if (!seen) {
            static const char *const names[NMODES + 1] = {"the mouse", "a controller's motion", "the right stick", "the touchpad", "the touch screen",
                                                          "the mouse, two players"};
            for (int k = 0; k < 64; k++) if (!logged[k]) { logged[k] = h ^ (uint64_t)mode; break; }
            LOG("[texts] %s (%s): %s text for %s\n", k_ours[g_known[i].ours].label, k_langs[g_known[i].lang], t ? "our" : "the game's",
                names[mode]);
        }
        if (!t) return false;
        *out = (const uint16_t *)t, *out_n = text_len(t);
        return true;
    }
    if (log_all) {  // (CTOAD_LOG_TEXTS=1: a text box's string with an icon, not one of ours - which text is it)
        bool icon = false;
        for (size_t i = 0; i < n && s[i] && !icon; i++) icon = s[i] >= 0xE000 && s[i] <= 0xF8FF;
        if (icon) {
            char buf[256];
            size_t k = 0;
            for (size_t i = 0; i < n && s[i] && k + 8 < sizeof buf; i++)
                k += (size_t)snprintf(buf + k, sizeof buf - k, s[i] < 0x80 && s[i] >= 0x20 ? "%c" : "<%X>", s[i]);
            LOG("[texts] text box: %s\n", buf);
        }
    }
    return false;
}
