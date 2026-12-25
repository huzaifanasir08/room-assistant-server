# Training the "Hi Neura" wake word

The laptop client ([../voice_client.py](../voice_client.py)) wakes up on a
wake word detected by [openWakeWord](https://github.com/dscripka/openWakeWord)
on the laptop itself. openWakeWord ships ready-made models such as "Alexa", but
not "Hi Neura", so that one has to be trained once. Until it exists, the client
uses "Alexa".

This applies to the laptop client only. The ESP32 firmware detects "Alexa" on
the board with Espressif's WakeNet, which runs only models Espressif trains
(their wake-word customization service); an openWakeWord model can't be loaded
there. The server also accepts "Hi Neura" in a transcript, so the board's
server-side fallback (`X-Wake-Word: required`) understands both.

You do this once. It takes about an hour, most of it waiting.

## What you need

- A Google account, for Google Colab (free).
- Nothing else. The notebook builds its training clips with text-to-speech,
  so you don't record or upload your own voice.

## Steps

1. Open openWakeWord's training notebook, the one its README links as the
   simple Google Colab notebook:
   <https://colab.research.google.com/drive/1q1oe2zOyZp7UsB3jJiQ1IFn8z5YfjwEb?usp=sharing>
2. Sign in, then choose **Runtime → Change runtime type → T4 GPU**. A GPU makes
   training much faster.
3. In the settings at the top, set the target phrase to **`hi neura`**. The
   phrase you train is exactly the phrase you'll have to say.
   - If the notebook lets you listen to a generated example, check that it
     sounds like "hi NOO-rah". If it doesn't, try a spelling that sounds right
     to the text-to-speech, such as `hi noora`, and listen again.
   - Leave the other settings at their defaults the first time.
4. Choose **Runtime → Run all** and wait until the last cell finishes, about an
   hour.
5. Download the model file it produces. Take the **`.onnx`** file: on Windows,
   openWakeWord only runs ONNX models. If it only offers `.tflite`, ask for
   help instead of renaming the file.
6. Save it as **`tools/hi_neura.onnx`** in this repository.

## Use it

```sh
python tools/voice_client.py --esp
```

The startup line should say `Wake word: "Hi Neura".` Everything runs offline
from now on: the model file stays on your PC.

- To compare it with Alexa: `python tools/voice_client.py --wake-model alexa`.
- If it wakes up too easily or too rarely, change `WAKE_THRESHOLD` in
  `voice_client.py`. It is 0.7 now: higher means stricter, lower means more
  sensitive.
