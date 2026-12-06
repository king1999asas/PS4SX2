# Intro de PPsuperIA2

Genera ps4/vm/assets/intro (fotogramas JPEG 1280x720 a 30 fps, audio PCM 48 kHz estéreo y manifest.txt).

```
python3 intro2.py out      # 240 fotogramas (consola original con tapa, acabado rojo)
python3 audio.py out/audio_s16le_48k_stereo.pcm
```

intro.py contiene las utilidades comunes (fondo, logotipo, disco) y la primera versión.
