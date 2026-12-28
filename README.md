# PPK VOX (VST3)

## Build (GitHub, အခမဲ့)
1. github.com မှာ repository အသစ်ဖွင့်ပါ။
2. ဒီ folder ထဲက ဖိုင်အားလုံးကို တင်ပါ။ `.github/workflows/build.yml` ပါရမယ်။
3. Actions tab → "Build PPK VOX" → ပြီးရင် Artifacts မှ PPK-VOX-Windows (သို့ macOS) ကို download ဆွဲပါ။

## Install
- Windows: `PPK VOX.vst3` folder ကို `C:\Program Files\Common Files\VST3\` ထဲ ထည့်ပါ။
- macOS: `/Library/Audio/Plug-Ins/VST3/` ထဲ ထည့်ပါ (sign မလုပ်ထားလို့ macOS က ပိတ်နိုင်ပါတယ်)။
- FL Studio: Options → Manage plugins → Find installed plugins

## သုံးနည်း
1. Vocal mixer track ပေါ် PPK VOX ထည့်ပါ။
2. CAPTURE နှိပ် → DAW မှာ Play → ပြီးရင် Stop။
3. Effect ရွေးပြီး waveform ပေါ် ဖိဆွဲပါ။
4. DAW ပြန် Play ရင် effect ပါတဲ့အသံ ထွက်ပါမယ်။ DRAG TO DAW / EXPORT WAV လည်း ရပါတယ်။

Capture အများဆုံး ၅ မိနစ်။ JUCE ကို သုံးထားလို့ ရောင်းမယ်ဆိုရင် JUCE license ကို အရင်စစ်ပါ။
