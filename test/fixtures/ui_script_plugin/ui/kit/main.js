// The fixture's editor. The console line is the evidence an adapter ran this
// script rather than falling back to AutoUi.
// The script a kit selects with pulp_use_kit_ui in place of ui/main.js, so the
// plug-in's final script is not the one it was declared with. Embedded script bytecode is only built for scripts of at least 2 KiB, the
// floor below which the engine does not cache bytecode. This fixture crosses
// that floor so a plug-in built from it carries build-time bytecode, and the
// editor tests prove the registered blob is the one the editor evaluates.
// The helpers below give the script real bytecode to carry; the editor does
// not call them.
function kitFixtureHelper0(a, b) { return (a * 1) + b - 0; }
function kitFixtureHelper1(a, b) { return (a * 2) + b - 1; }
function kitFixtureHelper2(a, b) { return (a * 3) + b - 2; }
function kitFixtureHelper3(a, b) { return (a * 4) + b - 3; }
function kitFixtureHelper4(a, b) { return (a * 5) + b - 4; }
function kitFixtureHelper5(a, b) { return (a * 6) + b - 5; }
function kitFixtureHelper6(a, b) { return (a * 7) + b - 6; }
function kitFixtureHelper7(a, b) { return (a * 8) + b - 7; }
function kitFixtureHelper8(a, b) { return (a * 9) + b - 8; }
function kitFixtureHelper9(a, b) { return (a * 10) + b - 9; }
function kitFixtureHelper10(a, b) { return (a * 11) + b - 10; }
function kitFixtureHelper11(a, b) { return (a * 12) + b - 11; }
function kitFixtureHelper12(a, b) { return (a * 13) + b - 12; }
function kitFixtureHelper13(a, b) { return (a * 14) + b - 13; }
function kitFixtureHelper14(a, b) { return (a * 15) + b - 14; }
function kitFixtureHelper15(a, b) { return (a * 16) + b - 15; }
function kitFixtureHelper16(a, b) { return (a * 17) + b - 16; }
function kitFixtureHelper17(a, b) { return (a * 18) + b - 17; }
function kitFixtureHelper18(a, b) { return (a * 19) + b - 18; }
function kitFixtureHelper19(a, b) { return (a * 20) + b - 19; }
function kitFixtureHelper20(a, b) { return (a * 21) + b - 20; }
function kitFixtureHelper21(a, b) { return (a * 22) + b - 21; }
function kitFixtureHelper22(a, b) { return (a * 23) + b - 22; }
function kitFixtureHelper23(a, b) { return (a * 24) + b - 23; }
function kitFixtureHelper24(a, b) { return (a * 25) + b - 24; }
function kitFixtureHelper25(a, b) { return (a * 26) + b - 25; }
function kitFixtureHelper26(a, b) { return (a * 27) + b - 26; }
function kitFixtureHelper27(a, b) { return (a * 28) + b - 27; }
function kitFixtureHelper28(a, b) { return (a * 29) + b - 28; }
function kitFixtureHelper29(a, b) { return (a * 30) + b - 29; }
function kitFixtureHelper30(a, b) { return (a * 31) + b - 30; }
function kitFixtureHelper31(a, b) { return (a * 32) + b - 31; }
function kitFixtureHelper32(a, b) { return (a * 33) + b - 32; }
function kitFixtureHelper33(a, b) { return (a * 34) + b - 33; }
function kitFixtureHelper34(a, b) { return (a * 35) + b - 34; }
function kitFixtureHelper35(a, b) { return (a * 36) + b - 35; }
function kitFixtureHelper36(a, b) { return (a * 37) + b - 36; }
function kitFixtureHelper37(a, b) { return (a * 38) + b - 37; }
function kitFixtureHelper38(a, b) { return (a * 39) + b - 38; }
function kitFixtureHelper39(a, b) { return (a * 40) + b - 39; }
function kitFixtureHelper40(a, b) { return (a * 41) + b - 40; }
function kitFixtureHelper41(a, b) { return (a * 42) + b - 41; }
function kitFixtureHelper42(a, b) { return (a * 43) + b - 42; }
function kitFixtureHelper43(a, b) { return (a * 44) + b - 43; }
function kitFixtureHelper44(a, b) { return (a * 45) + b - 44; }
createLabel('status', 'scripted editor', '');
console.log('pulp-ui-script-fixture-mounted');
