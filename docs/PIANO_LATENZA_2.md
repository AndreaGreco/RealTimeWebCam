# Seconda revisione C++ — stabilità e latenza RTSP → Zoom

Il [primo piano](PIANO_LATENZA.md) resta chiuso. Questa revisione parte da circa
250 ms riferiti dalla camera a Zoom. Resta da distinguere la visualizzazione locale
da quella remota. I problemi sotto derivano dalla lettura dei sorgenti e vanno
verificati su Windows. Nessun guadagno in millisecondi è dato per acquisito.

**Obiettivo:** evitare blocchi, frame invalidi e ritardo residuo dopo un disturbo.
Mantenere la fluidità a regime. Fermarsi dopo le misure se il percorso locale è
già veloce e il recupero funziona.

| Stato | Passo | Priorità |
|---|---|---|
| ☐ | 1. Rendere sicuro il fallback GPU/CPU | Alta |
| ☐ | 2. Eliminare le attese che possono bloccare lo stop | Alta |
| ☐ | 3. Serializzare avvio, consegna e arresto | Alta |
| ☐ | 4. Proteggere gli slot NV12 durante le riattivazioni | Alta |
| ☐ | 5. Correggere i contatori e misurare la consegna | Alta per la diagnosi |
| ☐ | 6. Correggere il recupero dopo accumulo di ritardo | Condizionata al test 5 |

## Metodo e riferimento iniziale

- Base aggiornata al commit d27d13e (FFmpeg 9.1). Durante la trasmissione
  il producer copia lo slot per il pannello prima del commit. Il renderer
  disegna in seguito sul proprio thread. Il limite nominale di 15 fps vale
  solo per il pannello live. Per verificare la consegna usare un consumer esterno.
- Leggere [CLAUDE.md](../CLAUDE.md). Una modifica verificabile per volta.
  Conservare il percorso nativo FFmpeg, il triple buffer, la consegna su evento
  e il timer di riserva. Solo il Frame Server crea gli oggetti condivisi.
- Prima delle modifiche misurare in Release x64 sulla stessa macchina, con la
  stessa sorgente, risoluzione, fps, trasporto effettivo e modalità HW/SW.
  Inquadrare un cronometro e fotografare insieme originale e riproduzione.
  Raccogliere almeno 20 letture per percorso dopo il riscaldamento. Annotare
  mediana e intervallo, distinguendo preview interna, webcam virtuale in OBS
  o Fotocamera e Zoom locale. Registrare Zoom remoto a parte. I programmi
  hanno rendering diversi, quindi le differenze non isolano il Frame Server.
- Su Windows compilare x64 in Visual Studio. Dopo modifiche a VirtualCamera
  distribuire la DLL con deploy_vcam.ps1 come descritto in CLAUDE.md.
  Verificare anche la camera persistente e la ripresa dopo perdita RTSP.
  Spuntare un passo solo dopo aver registrato prova, esito ed eventuali limiti.

## 1. Rendere sicuro il fallback GPU/CPU

**File** — VirtualCamera/FrameGenerator.cpp, MediaStream.cpp e RTCamNative/FfmpegRtspSource.cpp.

- Oggi HasD3DManager verifica solo la texture. Un errore successivo può lasciare
  il convertitore nullo. Preparare le risorse GPU temporaneamente e attivarle
  solo a inizializzazione completa. In caso di errore liberarle, controllare
  l'esito di EnsureRenderTarget e verificare la bitmap prima del Lock.
- Evitare di rimuovere i buffer dal sample NV12 dell'allocator per costruire
  l'input RGB del convertitore. Usare un sample di ingresso separato.
  Se la generazione fallisce, produrre nero NV12 valido oppure propagare
  l'errore a DispatchSamples. Mai consegnare il sample grezzo.
- Controllare le allocazioni FFmpeg, le righe restituite da sws_scale e gli
  esiti delle copie MF. Garantire unlock e AbortWrite su errore. Se fallisce
  il trasferimento GPU diretto, provare il percorso di conversione già presente.

**Prova** — In Debug simulare un errore dopo la creazione della texture e uno
durante la conversione. Avviare senza sorgente, collegarla, interromperla per
oltre 2 s e ripristinarla. Verificare assenza di crash, immagini residue e
sample invalidi, sia con immagine offline sia senza.

## 2. Eliminare le attese che possono bloccare lo stop

**File** — VirtualCamera/MediaStream.cpp, VCamMediaSource.cpp e RTCamNative/Nv12PanelRenderer.cpp.

- Nei due GetEvent copiare il riferimento COM alla coda sotto lock e rilasciare
  il lock prima dell'attesa bloccante. Durante Shutdown staccare la coda sotto
  lo stesso lock e risvegliare chi attende tramite Shutdown della coda.
- In Nv12PanelRenderer::Stop modificare il predicato di arresto sotto _frameMutex, poi
  notificare e fare join fuori dal mutex. Coprire anche l'avvio fallito.

**Prova** — Con coda vuota chiamare GetEvent(0) da un thread di test e generare
un evento o richiedere Shutdown da un altro. Entrambi devono terminare.
Ripetere 50 aperture e chiusure della preview, anche prima del primo frame.
Ripetere con webcam attiva e finestra minimizzata, quando il renderer attende
senza ricevere frame.

## 3. Serializzare avvio, consegna e arresto

**File** — VirtualCamera/MediaStream.cpp/.h, RTCamNative/FfmpegExports.cpp e gestione timeout in RTVirtualCamera/MainForm.cs.

- Preparare allocator, richieste, stato e callback prima di annunciare
  MEStreamStarted. Oggi un successivo _requests.clear() può perdere una
  richiesta appena accettata. Sincronizzare tutte le letture e scritture
  di _state. Gestire esplicitamente le richieste durante pausa e arresto.
- Disabilitare il riarmo prima di drenare le callback, senza attendere sotto
  il lock usato dalle callback. Conservare il token se l'allocator è vuoto.
- Serializzare Start/Stop del producer globale. Verificare che un worker
  scaduto non possa chiudere il writer di un avvio successivo. Associare il
  rollback alla sessione interessata se i worker possono sovrapporsi.
- Coordinare VCam_SetLiveViewWindow con VCam_StopFfmpegProducer. Evitare
  avvii o join concorrenti sullo stesso thread del renderer, anche quando
  la riconnessione coincide con lo stop.

**Prova** — Richiedere un sample appena arriva MEStreamStarted. Ripetere
avvio, pausa, ripresa e stop con consumer attivo. Forzare un timeout seguito
da riavvio. Nessun token perso in esecuzione, nessuna consegna dopo lo stop
completato e nessuna interruzione della nuova sessione.

## 4. Proteggere gli slot NV12 durante le riattivazioni

**File** — Shared/VCamFrameChannel.h, VirtualCamera/FrameChannelReader.cpp,
VCamMediaSource.cpp e RTCamNative/FrameChannelWriter.cpp.

- Validare su entrambi i lati dimensioni positive, pari ed entro i limiti,
  formato NV12, stride uguale alla larghezza, numero di slot e dimensione
  arrotondata previsti dalla versione corrente. Usare calcoli a 64 bit e
  verificare che la vista copra il mapping previsto. Rifiutare geometrie
  incompatibili prima di avviare anche la preview.
- In AcquireLatest includere bytesPerSlot nello snapshot del seqlock.
  Calcolare gli indirizzi solo dai valori locali validati. Applicare la
  stessa regola a BeginWrite.
- Coordinare il reset dell'header con CommitWrite. Il doppio incremento del
  seqlock non serializza due scrittori. Scartare una scrittura iniziata
  prima del reset anche a parità di geometria. Se serve un campo generazione,
  aumentare VCAM_FRAMES_STRUCT_VERSION, aggiornare entrambe le DLL insieme
  e riavviare il Frame Server. Evitare un lock durante la copia dei pixel.

**Prova** — Sospendere in Debug una scrittura tra BeginWrite e CommitWrite,
riattivare la camera a risoluzione uguale e poi diversa, riprendere la
scrittura. Il vecchio frame non deve apparire nella nuova sessione.
Verificare il rifiuto di dimensioni dispari, stride errato e slot fuori vista.

## 5. Correggere i contatori e misurare la consegna

**File** — RTCamNative/FfmpegRtspSource.cpp/.h, FfmpegExports.cpp,
FfmpegPreviewPlayer.cpp, Nv12PanelRenderer.cpp, VirtualCamera/MediaStream.cpp
e wrapper C# interessati.

- In modalità webcam drift e dropped sono fissati a zero. Anche la preview
  azzera dropped. Esporre direttamente dal producer il drift PTS e i contatori
  tramite P/Invoke. Mostrare un valore assente quando mancano PTS validi.
  Evitare modifiche al formato condiviso delle statistiche per questi dati.
- Separare frame decodificati, pubblicati, omessi durante il recupero e
  pubblicazioni fallite. Contare a parte i pacchetti saltati fino al keyframe.
  Un mancato acquire può alimentare il watchdog del decoder senza incrementare
  i frame pubblicati. Contare una consegna solo dopo MEMediaSample riuscito.
- In diagnostica usare QueryPerformanceCounter e correlare per sessione e
  frameSeq il commit del writer, l'acquisizione dello slot e l'accodamento
  riuscito di MEMediaSample. Registrare anche la durata di download/conversione.
  Usare tracce attivabili, senza scritture sincrone su file per frame.
  Separare duplicati, frame sintetici e attese del consumer.
- A Zoom aperto confrontare pannello visibile e app minimizzata. Misurare
  WantsFrame e Submit prima di CommitWrite. La copia NV12 sul thread di
  decodifica sfugge alle misure che iniziano dal commit. Distinguere i frame
  copiati da quelli saltati per il limite del pannello, escludendo questi
  ultimi dagli scarti della webcam.
  Eseguire tre intervalli di 60 s con pannello visibile, minimizzato e di
  nuovo visibile. Tenere Zoom visibile e la sorgente invariata. Verificare
  che Submit non venga chiamato durante la minimizzazione a regime e che
  il pannello riprenda senza riaprire RTSP. Confrontare il P95 del tempo
  da fine conversione NV12 a MEMediaSample e gli fps consegnati a Zoom.
- Riportare mediana e P95 su 60 s a regime. Il drift dal primo PTS misura
  l'accumulo relativo. Per la latenza camera-schermo ripetere la prova ottica.

**Prova decisiva** — Su TCP introdurre una pausa controllata di 0,5–1 s
inferiore al timeout, mantenendo la connessione. Ripetere cinque volte.
Annotare congelamento, tempo di recupero, drift prima e dopo il keyframe
e ritardo ottico residuo. Distinguere i casi in cui avviene una riconnessione.

**Quando fermarsi** — Se il ritardo ottico torna al riferimento entro la
variabilità della prova e la consegna locale resta rapida, chiudere qui.
Se emerge un collo di bottiglia locale diverso, documentarlo prima di
proporre un intervento dedicato.

### Misure ETW

Il codice del passo 5 è predisposto. La prova Windows è ancora da eseguire.

1. Aggiornare app e DLL insieme. Abilitare `RTVCAM_TRACE=1` a livello macchina,
   riavviare Frame Server e app verificando che entrambi vedano la variabile.
   Lasciare `RTVCAM_LOG` disabilitato. Acquisire il provider ETW
   `964d4572-adb9-4f3a-8170-fcbecec27467` con TraceSpy o un lettore equivalente.
2. Con Zoom come unico consumer, esportare un file di testo per ciascuna
   condizione stabile, in UTF-8 o UTF-16 con BOM, un evento per riga.
   Includere almeno 65 s per file e mantenere la stessa connessione.
   Conservare i messaggi completi `RTVCAM commit`, `RTVCAM delivery`
   e `RTVCAM recovery`. Disabilitare la traccia a fine prova.
3. Dalla radice del progetto eseguire con Python 3.9 o successivo
   `python tools/delivery_stats.py visibile.txt minimizzata.txt ripristinata.txt`.
   Per ciascun file lo script salta i primi 2 s dal primo commit tracciato e
   analizza i successivi 60 s. Controllare eventuali eventi persi e consegne
   prive di correlazione prima di interpretare i percentili.

La coppia `session` e `seq` identifica un frame. La sessione del mapping è
`frameSeq - framesWritten`, costante fino alla riattivazione. I tempi sono tick
QPC alla frequenza `hz`. Il commit è campionato subito prima del rilascio del
seqlock. Le latenze di consegna includono solo frame nuovi. Il conteggio degli
fps totali comprende anche duplicati e sintetici. L'attesa del consumer misura
il tempo con una consegna dovuta e nessuna richiesta pendente, anche se arrivano
altri frame. Non va sottratta dalla latenza di un singolo frame.

La UI mostra gli fps decodificati e somma gli scarti di recupero ai fallimenti
di conversione o pubblicazione. Le omissioni interne del decoder non producono
frame contabili. I pacchetti saltati fino al keyframe restano distinti.
`panel=cap` indica il limite fps, `hidden` un pannello non attivo o non visibile,
`copy` una chiamata a Submit. Per le pause TCP confrontare gli eventi
`catchUp`, `caughtUp`, `resync`, `keyframe` e `afterFlush`. Al keyframe è
registrato l'ultimo drift decodificato. Dopo il flush il riferimento PTS viene
ancora reimpostato, quindi uno zero non dimostra il recupero ottico. Un nuovo
`first` con aumento di `disconnects` segnala una riconnessione.

## 6. Recupero dopo accumulo di ritardo, solo se riproducibile

**File** — RTCamNative/FfmpegRtspSource.cpp, DecodeLoop.

Il primo keyframe disponibile può essere ancora in coda. Oggi il reset di
haveClockBase può azzerare il drift visualizzato mentre il ritardo rimane.

- Conservare il riferimento precedente attraverso il flush quando i PTS
  sono continui. Verificare il ritardo residuo sul primo frame decodificato.
- Gestire separatamente PTS assenti, discontinuità e nuove connessioni.
  Limitare il recupero per evitare salti ripetuti o congelamenti indefiniti.
  Conservare inizialmente soglia, isteresi e impostazioni RTSP attuali.
- Ripetere le prove del passo 5 con GOP breve e lungo. Verificare anche
  una sessione stabile di almeno 30 minuti. Accettare la modifica solo se
  diminuisce il ritardo residuo senza aumentare blocchi o riconnessioni.

## Fuori ambito

Nessuna nuova pipeline GPU condivisa, riscrittura della preview, modifica
del numero di buffer, tuning del timer o cambio dei default TCP/UDP e del
latency cap. Lo step 10 escluso dal primo piano resta escluso.
