#include <juce_audio_utils/juce_audio_utils.h>
#include <atomic>
#include "Dsp.h"

static const char* const fxNames[] = { "Backverb", "Stutter", "Echo Throw", "Deep", "High", "Tape Stop", "Doubler" };
static const juce::uint32 fxColours[] = { 0xffb79cff, 0xff63d6e8, 0xffff85b3, 0xffff8a65, 0xff7ee08a, 0xffffc857, 0xff72a7ff };
constexpr double tailSeconds = 3.0;
constexpr double maxCaptureSeconds = 300.0;

//==============================================================================
class PPKProcessor : public juce::AudioProcessor
{
public:
    PPKProcessor()
        : AudioProcessor (BusesProperties().withInput ("Input", juce::AudioChannelSet::stereo(), true)
                                           .withOutput ("Output", juce::AudioChannelSet::stereo(), true)) {}

    void prepareToPlay (double sr, int) override { hostRate = sr; }
    void releaseResources() override {}

    bool isBusesLayoutSupported (const BusesLayout& l) const override
    {
        const auto out = l.getMainOutputChannelSet();
        return l.getMainInputChannelSet() == out
            && (out == juce::AudioChannelSet::mono() || out == juce::AudioChannelSet::stereo());
    }

    void processBlock (juce::AudioBuffer<float>& buffer, juce::MidiBuffer&) override
    {
        juce::ScopedNoDenormals noDenormals;
        const int n = buffer.getNumSamples(), chans = buffer.getNumChannels();
        bool playing = false, hasTime = false;
        juce::int64 time = 0;

        if (auto* head = getPlayHead())
            if (auto pos = head->getPosition())
            {
                playing = pos->getIsPlaying();
                if (auto t = pos->getTimeInSamples()) { time = *t; hasTime = true; }
                if (auto b = pos->getBpm()) if (*b > 20.0) bpm = *b;
            }

        const juce::SpinLock::ScopedTryLockType lock (audioLock);
        if (! lock.isLocked() || chans == 0) return;

        if (capturing)
        {
            const bool standalone = wrapperType == wrapperType_Standalone;
            if (! standalone && ! (playing && hasTime)) { if (written > 0) capturing = false; return; }
            if (written == 0) captureStart = standalone ? 0.0 : (double) time / hostRate;
            else if (! standalone && std::abs ((double) time / hostRate - (captureStart + written / captureRate)) > 0.05)
            { capturing = false; return; } // loop or jump ends the take

            const int count = juce::jmin (n, captureBuffer.getNumSamples() - written);
            for (int c = 0; c < 2; ++c)
                captureBuffer.copyFrom (c, written, buffer, juce::jmin (c, chans - 1), 0, count);
            written += count;
            if (written >= captureBuffer.getNumSamples()) capturing = false;
            if (standalone) buffer.clear(); // avoid mic feedback
            return;
        }

        const int total = rendered.getNumSamples();
        if (total == 0) return;
        const double step = captureRate / hostRate;

        if (playing && hasTime)
        {
            previewPos = -1.0;
            const double first = ((double) time / hostRate - captureStart) * captureRate;
            for (int i = 0; i < n; ++i)
            {
                const double idx = first + i * step;
                if (idx < 0 || idx >= total - 1) continue;
                for (int c = 0; c < chans; ++c)
                {
                    const float v = ppk::at (rendered.getReadPointer (juce::jmin (c, 1)), (size_t) total, idx);
                    if (idx < dryLength) buffer.setSample (c, i, v);
                    else                 buffer.addSample (c, i, v); // effect tails
                }
            }
        }
        else if (previewPos >= 0)
        {
            double p = previewPos;
            for (int i = 0; i < n; ++i, p += step)
                for (int c = 0; c < chans; ++c)
                    buffer.setSample (c, i, ppk::at (rendered.getReadPointer (juce::jmin (c, 1)), (size_t) total, p));
            previewPos = p < total ? p : -1.0;
        }
    }

    //==========================================================================
    void startCapture()
    {
        const juce::ScopedLock data (dataLock);
        juce::AudioBuffer<float> fresh (2, (int) (hostRate * maxCaptureSeconds));
        fresh.clear();
        regions.clear();
        dry.setSize (2, 0);
        const juce::SpinLock::ScopedLockType lock (audioLock);
        captureBuffer = std::move (fresh);
        rendered.setSize (2, 0);
        captureRate = hostRate;
        written = 0;
        previewPos = -1.0;
        capturing = true;
        pending = true;
    }

    // moves the recorded take into "dry"; call on the message thread
    void finishCapture()
    {
        {
            const juce::ScopedLock data (dataLock);
            if (! pending) return;
            {
                const juce::SpinLock::ScopedLockType lock (audioLock);
                capturing = false;
                pending = false;
            }
            dry.setSize (2, written);
            for (int c = 0; c < 2 && written > 0; ++c)
                dry.copyFrom (c, 0, captureBuffer, c, 0, written);
            captureBuffer.setSize (2, 0);
        }
        rebuild();
    }

    // loads an audio file in place of a capture; it plays from the start of the song
    bool loadFile (const juce::File& file)
    {
        juce::AudioFormatManager formats;
        formats.registerBasicFormats();
        std::unique_ptr<juce::AudioFormatReader> reader (formats.createReaderFor (file));
        if (reader == nullptr || reader->lengthInSamples <= 0 || reader->sampleRate <= 0) return false;

        const int length = (int) juce::jmin (reader->lengthInSamples, (juce::int64) (reader->sampleRate * maxCaptureSeconds));
        juce::AudioBuffer<float> loaded (2, length);
        if (! reader->read (&loaded, 0, length, 0, true, true)) return false;
        {
            const juce::ScopedLock data (dataLock);
            {
                const juce::SpinLock::ScopedLockType lock (audioLock);
                capturing = false;
                pending = false;
                captureRate = reader->sampleRate;
                captureStart = 0.0;
                previewPos = -1.0;
            }
            regions.clear();
            dry = std::move (loaded);
        }
        rebuild();
        return true;
    }

    void rebuild()
    {
        const juce::ScopedLock data (dataLock);
        const int len = dry.getNumSamples();
        const int total = len > 0 ? len + (int) (captureRate * tailSeconds) : 0;
        juce::AudioBuffer<float> result (2, total);
        for (int c = 0; c < 2 && total > 0; ++c)
        {
            ppk::Buf in ((size_t) total, 0.0f);
            std::copy (dry.getReadPointer (c), dry.getReadPointer (c) + len, in.begin());
            const auto out = ppk::render (in, captureRate, regions, bpm);
            result.copyFrom (c, 0, out.data(), total);
        }
        const juce::SpinLock::ScopedLockType lock (audioLock);
        rendered = std::move (result);
        dryLength = len;
    }

    void preview()     { const juce::SpinLock::ScopedLockType lock (audioLock); previewPos = 0.0; }
    void stopPreview() { const juce::SpinLock::ScopedLockType lock (audioLock); previewPos = -1.0; }

    juce::File writeWav (const juce::File& file)
    {
        juce::AudioBuffer<float> copy;
        { const juce::ScopedLock data (dataLock); copy.makeCopyOf (rendered); }
        if (copy.getNumSamples() == 0) return {};
        const float peak = copy.getMagnitude (0, copy.getNumSamples());
        if (peak > 1.0f) copy.applyGain (1.0f / peak);

        file.deleteFile();
        std::unique_ptr<juce::OutputStream> stream = file.createOutputStream();
        if (stream == nullptr) return {};
        juce::WavAudioFormat format;
        auto writer = format.createWriterFor (stream, juce::AudioFormatWriterOptions{}
                          .withSampleRate (captureRate).withNumChannels (2).withBitsPerSample (24));
        if (writer == nullptr || ! writer->writeFromAudioSampleBuffer (copy, 0, copy.getNumSamples())) return {};
        return file;
    }

    //==========================================================================
    void getStateInformation (juce::MemoryBlock& dest) override
    {
        const juce::ScopedLock data (dataLock);
        juce::ValueTree state ("PPKVOX");
        state.setProperty ("rate", captureRate, nullptr);
        state.setProperty ("start", captureStart, nullptr);
        state.setProperty ("bpm", bpm.load(), nullptr);
        for (const auto& r : regions)
        {
            juce::ValueTree v ("R");
            v.setProperty ("fx", r.fx, nullptr);
            v.setProperty ("a", r.a, nullptr);
            v.setProperty ("b", r.b, nullptr);
            v.setProperty ("amt", r.amt, nullptr);
            v.setProperty ("lvl", r.lvl, nullptr);
            state.appendChild (v, nullptr);
        }
        if (dry.getNumSamples() > 0)
        {
            juce::MemoryBlock audio;
            {
                std::unique_ptr<juce::OutputStream> stream = std::make_unique<juce::MemoryOutputStream> (audio, false);
                juce::FlacAudioFormat flac;
                if (auto writer = flac.createWriterFor (stream, juce::AudioFormatWriterOptions{}
                        .withSampleRate (captureRate).withNumChannels (2).withBitsPerSample (24)))
                    writer->writeFromAudioSampleBuffer (dry, 0, dry.getNumSamples());
            }
            state.setProperty ("audio", juce::var (audio), nullptr);
        }
        juce::MemoryOutputStream out (dest, false);
        state.writeToStream (out);
    }

    void setStateInformation (const void* d, int size) override
    {
        const auto state = juce::ValueTree::readFromData (d, (size_t) size);
        if (! state.hasType ("PPKVOX")) return;
        {
            const juce::ScopedLock data (dataLock);
            {
                const juce::SpinLock::ScopedLockType lock (audioLock);
                capturing = false;
                pending = false;
                captureRate = state.getProperty ("rate", 44100.0);
                captureStart = state.getProperty ("start", 0.0);
            }
            bpm = (double) state.getProperty ("bpm", 120.0);
            regions.clear();
            for (const auto& v : state)
                regions.push_back ({ juce::jlimit (0, ppk::NumFx - 1, (int) v["fx"]),
                                     (double) v["a"], (double) v["b"], (float) v["amt"], (float) v["lvl"] });
            dry.setSize (2, 0);
            if (auto* block = state["audio"].getBinaryData())
            {
                juce::FlacAudioFormat flac;
                std::unique_ptr<juce::AudioFormatReader> reader (
                    flac.createReaderFor (new juce::MemoryInputStream (*block, false), true));
                if (reader != nullptr)
                {
                    dry.setSize (2, (int) reader->lengthInSamples);
                    reader->read (&dry, 0, dry.getNumSamples(), 0, true, true);
                }
            }
        }
        rebuild();
    }

    juce::AudioProcessorEditor* createEditor() override;
    bool hasEditor() const override { return true; }
    const juce::String getName() const override { return "PPK VOX"; }
    bool acceptsMidi() const override { return false; }
    bool producesMidi() const override { return false; }
    double getTailLengthSeconds() const override { return tailSeconds; }
    int getNumPrograms() override { return 1; }
    int getCurrentProgram() override { return 0; }
    void setCurrentProgram (int) override {}
    const juce::String getProgramName (int) override { return {}; }
    void changeProgramName (int, const juce::String&) override {}

    // dataLock guards dry and regions; audioLock guards what processBlock uses
    juce::CriticalSection dataLock;
    juce::SpinLock audioLock;
    juce::AudioBuffer<float> dry { 2, 0 };
    std::vector<ppk::Region> regions;
    std::atomic<bool> capturing { false };
    std::atomic<double> bpm { 120.0 };
    double captureRate = 44100.0;
    bool pending = false;

private:
    juce::AudioBuffer<float> captureBuffer, rendered;
    double hostRate = 44100.0, captureStart = 0.0, previewPos = -1.0;
    int written = 0, dryLength = 0;
};

//==============================================================================
class Wave : public juce::Component
{
public:
    Wave (PPKProcessor& p) : proc (p) {}

    int tool = 0, selected = -1;
    float amt = 0.6f, lvl = 1.0f;
    std::function<void()> onSelect;

    void paint (juce::Graphics& g) override
    {
        const auto area = getLocalBounds().toFloat();
        g.setColour (juce::Colour (0xff151b20));
        g.fillRoundedRectangle (area, 14.0f);
        g.setFont (14.0f);

        const juce::ScopedLock data (proc.dataLock);
        const int len = proc.dry.getNumSamples();
        if (proc.capturing || len == 0)
        {
            g.setColour (juce::Colours::white.withAlpha (0.7f));
            g.drawText (proc.capturing ? "Recording... press play in your DAW, then stop"
                                       : "Drop a WAV / MP3 here, press LOAD, or press CAPTURE",
                        getLocalBounds(), juce::Justification::centred);
            return;
        }

        for (int x = 6; x < getWidth() - 6; x += 5)
        {
            const double t = timeAt ((float) x);
            const int s = (int) (t * proc.captureRate);
            const int count = juce::jmin (len - s, juce::jmax (1, (int) (5.0 * len / getWidth())));
            const float peak = count > 0 ? proc.dry.getMagnitude (s, count) : 0.0f;
            auto colour = juce::Colour (0xff8aa8a1);
            for (const auto& r : proc.regions)
                if (t >= r.a && t <= r.b) colour = juce::Colour (fxColours[r.fx]);
            const float h = juce::jmax (3.0f, juce::jmin (1.0f, peak) * area.getHeight() * 0.7f);
            g.setColour (colour);
            g.fillRoundedRectangle ((float) x, area.getCentreY() - h / 2, 3.0f, h, 1.5f);
        }

        for (int i = 0; i < (int) proc.regions.size(); ++i)
        {
            const auto& r = proc.regions[(size_t) i];
            const float x1 = xAt (r.a), x2 = xAt (r.b);
            const auto colour = juce::Colour (fxColours[r.fx]);
            g.setColour (colour.withAlpha (0.15f));
            g.fillRect (x1, 6.0f, x2 - x1, area.getHeight() - 30.0f);
            g.setColour (colour);
            g.fillRoundedRectangle (x1, area.getHeight() - 22.0f, juce::jmax (4.0f, x2 - x1), 17.0f, 6.0f);
            g.setColour (juce::Colour (0xff0b1014));
            g.drawText (fxNames[r.fx], juce::Rectangle<float> (x1, area.getHeight() - 22.0f, x2 - x1, 17.0f),
                        juce::Justification::centred, true);
            if (i == selected)
            {
                g.setColour (juce::Colours::white);
                g.drawRoundedRectangle (x1, 6.0f, x2 - x1, area.getHeight() - 30.0f, 8.0f, 1.5f);
            }
        }
    }

    void mouseDown (const juce::MouseEvent& e) override
    {
        {
            const juce::ScopedLock data (proc.dataLock);
            if (proc.capturing || proc.dry.getNumSamples() == 0) return;
            anchor = timeAt (e.position.x);
            selected = -1;
            drawing = false;
            for (int i = 0; i < (int) proc.regions.size(); ++i)
            {
                const auto& r = proc.regions[(size_t) i];
                if (r.fx == tool && anchor >= r.a && anchor <= r.b) selected = i;
            }
            if (selected < 0)
            {
                proc.regions.push_back ({ tool, anchor, anchor, amt, lvl });
                selected = (int) proc.regions.size() - 1;
                drawing = true;
            }
        }
        if (onSelect) onSelect();
        repaint();
    }

    void mouseDrag (const juce::MouseEvent& e) override
    {
        const juce::ScopedLock data (proc.dataLock);
        if (! drawing || ! juce::isPositiveAndBelow (selected, (int) proc.regions.size())) return;
        const double t = timeAt (e.position.x);
        proc.regions[(size_t) selected].a = juce::jmin (anchor, t);
        proc.regions[(size_t) selected].b = juce::jmax (anchor, t);
        repaint();
    }

    void mouseUp (const juce::MouseEvent&) override
    {
        if (! drawing) return;
        drawing = false;
        {
            const juce::ScopedLock data (proc.dataLock);
            if (juce::isPositiveAndBelow (selected, (int) proc.regions.size())
                 && proc.regions[(size_t) selected].b - proc.regions[(size_t) selected].a < 0.05)
            {
                proc.regions.erase (proc.regions.begin() + selected);
                selected = -1;
            }
        }
        proc.rebuild();
        repaint();
    }

private:
    double duration() const { return proc.dry.getNumSamples() / proc.captureRate; }
    double timeAt (float x) const { return juce::jlimit (0.0, 1.0, (x - 6.0) / juce::jmax (1.0, getWidth() - 12.0)) * duration(); }
    float xAt (double t) const { return (float) (6.0 + t / duration() * (getWidth() - 12.0)); }

    PPKProcessor& proc;
    double anchor = 0;
    bool drawing = false;
};

struct DragOut : public juce::TextButton
{
    DragOut() : juce::TextButton ("DRAG TO DAW") {}
    std::function<juce::File()> makeFile;
    bool dragging = false;

    void mouseDrag (const juce::MouseEvent& e) override
    {
        if (dragging || e.getDistanceFromDragStart() < 6 || ! makeFile) return;
        const auto file = makeFile();
        if (! file.existsAsFile()) return;
        dragging = true;
        juce::DragAndDropContainer::performExternalDragDropOfFiles ({ file.getFullPathName() }, false, this);
    }
    void mouseUp (const juce::MouseEvent& e) override { dragging = false; juce::TextButton::mouseUp (e); }
};

//==============================================================================
class PPKEditor : public juce::AudioProcessorEditor, public juce::FileDragAndDropTarget, private juce::Timer
{
public:
    PPKEditor (PPKProcessor& p) : AudioProcessorEditor (p), proc (p), wave (p)
    {
        for (auto* c : std::initializer_list<juce::Component*> { &load, &capture, &play, &stop, &undo, &del, &clear, &save, &drag, &wave, &amount, &level, &amountLabel, &levelLabel })
            addAndMakeVisible (c);

        for (int i = 0; i < ppk::NumFx; ++i)
        {
            auto& b = tools[i];
            b.setButtonText (fxNames[i]);
            b.setClickingTogglesState (true);
            b.setRadioGroupId (1);
            b.setColour (juce::TextButton::buttonColourId, juce::Colour (fxColours[i]).withAlpha (0.18f));
            b.setColour (juce::TextButton::buttonOnColourId, juce::Colour (fxColours[i]));
            b.setColour (juce::TextButton::textColourOnId, juce::Colour (0xff0b1014));
            b.onClick = [this, i] { wave.tool = i; wave.selected = -1; wave.repaint(); };
            addAndMakeVisible (b);
        }
        tools[0].setToggleState (true, juce::dontSendNotification);

        capture.onClick = [this]
        {
            if (proc.capturing) proc.finishCapture(); else proc.startCapture();
            wave.selected = -1;
            wave.repaint();
        };
        load.onClick = [this]
        {
            chooser = std::make_unique<juce::FileChooser> ("Load vocal",
                juce::File::getSpecialLocation (juce::File::userMusicDirectory), "*.wav;*.mp3;*.flac;*.aif;*.aiff;*.ogg");
            chooser->launchAsync (juce::FileBrowserComponent::openMode | juce::FileBrowserComponent::canSelectFiles,
                                  [this] (const juce::FileChooser& fc)
                                  { if (fc.getResult().existsAsFile()) open (fc.getResult()); });
        };
        play.onClick = [this] { proc.preview(); };
        stop.onClick = [this] { proc.stopPreview(); };
        undo.onClick = [this] { edit ([this] { if (! proc.regions.empty()) proc.regions.pop_back(); }); };
        clear.onClick = [this] { edit ([this] { proc.regions.clear(); }); };
        del.onClick = [this]
        {
            edit ([this] { if (juce::isPositiveAndBelow (wave.selected, (int) proc.regions.size()))
                               proc.regions.erase (proc.regions.begin() + wave.selected); });
        };
        save.onClick = [this]
        {
            chooser = std::make_unique<juce::FileChooser> ("Export WAV",
                juce::File::getSpecialLocation (juce::File::userMusicDirectory).getChildFile ("PPK VOX.wav"), "*.wav");
            chooser->launchAsync (juce::FileBrowserComponent::saveMode | juce::FileBrowserComponent::warnAboutOverwriting,
                                  [this] (const juce::FileChooser& fc)
                                  { if (fc.getResult() != juce::File()) proc.writeWav (fc.getResult().withFileExtension ("wav")); });
        };
        drag.makeFile = [this]
        {
            // a new name each time, so earlier drops in the DAW keep their audio
            auto dir = juce::File::getSpecialLocation (juce::File::userMusicDirectory).getChildFile ("PPK VOX");
            dir.createDirectory();
            return proc.writeWav (dir.getNonexistentChildFile ("PPK VOX take", ".wav"));
        };

        setupSlider (amount, amountLabel, "Amount", 0.0, 100.0, 60.0);
        setupSlider (level, levelLabel, "Level", 0.0, 150.0, 100.0);
        wave.onSelect = [this]
        {
            const juce::ScopedLock data (proc.dataLock);
            if (! juce::isPositiveAndBelow (wave.selected, (int) proc.regions.size())) return;
            const auto& r = proc.regions[(size_t) wave.selected];
            amount.setValue (r.amt * 100.0, juce::dontSendNotification);
            level.setValue (r.lvl * 100.0, juce::dontSendNotification);
        };

        setResizable (true, true);
        setResizeLimits (880, 440, 1600, 1000);
        setSize (900, 520);
        startTimerHz (15);
    }

    ~PPKEditor() override { if (proc.pending && ! proc.capturing) proc.finishCapture(); }

    bool isInterestedInFileDrag (const juce::StringArray& files) override
    {
        // ignore our own "DRAG TO DAW" file when it passes over the window
        return files.size() > 0 && ! juce::File (files[0]).getFileName().startsWith ("PPK VOX take")
            && juce::File (files[0]).hasFileExtension ("wav;mp3;flac;aif;aiff;ogg");
    }

    void filesDropped (const juce::StringArray& files, int, int) override { open (juce::File (files[0])); }

    void paint (juce::Graphics& g) override
    {
        g.setGradientFill (juce::ColourGradient (juce::Colour (0xff14463f), 0, 0, juce::Colour (0xff0b1014),
                                                 (float) getWidth() * 0.6f, (float) getHeight() * 0.7f, false));
        g.fillAll();
        g.setGradientFill (juce::ColourGradient (juce::Colour (0xff5ef2c2), 16, 0, juce::Colour (0xffff7a8a), 180, 0, false));
        g.setFont (30.0f);
        g.drawText ("PPK VOX", 16, 10, 200, 40, juce::Justification::centredLeft);
    }

    void resized() override
    {
        auto area = getLocalBounds().reduced (12);
        auto top = area.removeFromTop (40);
        for (auto* b : std::initializer_list<juce::Button*> { &drag, &save, &stop, &play, &capture, &load })
            b->setBounds (top.removeFromRight (b == &drag ? 130 : 105).reduced (3));

        area.removeFromTop (8);
        auto row = area.removeFromTop (56);
        const int w = row.getWidth() / ppk::NumFx;
        for (auto& b : tools) b.setBounds (row.removeFromLeft (w).reduced (3));

        auto bottom = area.removeFromBottom (40);
        for (auto* b : { &undo, &del, &clear }) b->setBounds (bottom.removeFromLeft (80).reduced (3));
        const int half = bottom.getWidth() / 2;
        auto left = bottom.removeFromLeft (half);
        amountLabel.setBounds (left.removeFromLeft (64));
        amount.setBounds (left);
        levelLabel.setBounds (bottom.removeFromLeft (50));
        level.setBounds (bottom);
        wave.setBounds (area.reduced (3, 8));
    }

private:
    void open (const juce::File& file)
    {
        if (! proc.loadFile (file))
            juce::AlertWindow::showMessageBoxAsync (juce::MessageBoxIconType::WarningIcon, "PPK VOX",
                                                    "Could not open this file. Try a WAV file.");
        wave.selected = -1;
        wave.repaint();
    }

    void setupSlider (juce::Slider& s, juce::Label& label, const char* name, double lo, double hi, double value)
    {
        label.setText (name, juce::dontSendNotification);
        s.setRange (lo, hi, 1.0);
        s.setValue (value, juce::dontSendNotification);
        s.setTextBoxStyle (juce::Slider::NoTextBox, false, 0, 0);
        s.onValueChange = [this]
        {
            wave.amt = (float) amount.getValue() / 100.0f;
            wave.lvl = (float) level.getValue() / 100.0f;
            {
                const juce::ScopedLock data (proc.dataLock);
                if (juce::isPositiveAndBelow (wave.selected, (int) proc.regions.size()))
                {
                    proc.regions[(size_t) wave.selected].amt = wave.amt;
                    proc.regions[(size_t) wave.selected].lvl = wave.lvl;
                }
            }
            if (! s_isDragging()) proc.rebuild();
        };
        s.onDragEnd = [this] { proc.rebuild(); };
    }

    bool s_isDragging() const { return amount.isMouseButtonDown() || level.isMouseButtonDown(); }

    void edit (std::function<void()> change)
    {
        if (proc.capturing) return;
        { const juce::ScopedLock data (proc.dataLock); change(); }
        wave.selected = -1;
        proc.rebuild();
        wave.repaint();
    }

    void timerCallback() override
    {
        if (proc.pending && ! proc.capturing) { proc.finishCapture(); wave.repaint(); }
        capture.setButtonText (proc.capturing ? "STOP REC" : "CAPTURE");
    }

    PPKProcessor& proc;
    Wave wave;
    juce::TextButton load { "LOAD" }, capture { "CAPTURE" }, play { "PREVIEW" }, stop { "STOP" }, undo { "Undo" },
                     del { "Delete" }, clear { "Clear" }, save { "EXPORT WAV" };
    juce::TextButton tools[ppk::NumFx];
    DragOut drag;
    juce::Slider amount, level;
    juce::Label amountLabel, levelLabel;
    std::unique_ptr<juce::FileChooser> chooser;
};

juce::AudioProcessorEditor* PPKProcessor::createEditor() { return new PPKEditor (*this); }
juce::AudioProcessor* JUCE_CALLTYPE createPluginFilter() { return new PPKProcessor(); }
