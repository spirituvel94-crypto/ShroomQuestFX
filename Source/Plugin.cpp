#include <juce_audio_utils/juce_audio_utils.h>
#include <juce_gui_extra/juce_gui_extra.h>
#include "BinaryData.h"

class Processor : public juce::AudioProcessor
{
public:
    Processor() : AudioProcessor (BusesProperties().withOutput ("Output", juce::AudioChannelSet::stereo(), true)) {}

    // Receives a mono 16-bit 44.1 kHz WAV (44 byte header) from the interface
    void setAudio (const juce::MemoryBlock& wav, bool loop)
    {
        if (wav.getSize() <= 44) return;
        const int n = (int) ((wav.getSize() - 44) / 2);
        auto* src = static_cast<const char*> (wav.getData()) + 44;
        juce::AudioBuffer<float> b (1, n);
        for (int i = 0; i < n; ++i)
            b.setSample (0, i, (short) juce::ByteOrder::littleEndianShort (src + 2 * i) / 32768.0f);

        if (loop)
        {
            auto dir = juce::File::getSpecialLocation (juce::File::userDocumentsDirectory).getChildFile ("ShroomQuestFX");
            dir.createDirectory();
            loopFile = dir.getChildFile ("shroom-loop-" + juce::String (juce::Time::currentTimeMillis()) + ".wav");
            loopFile.replaceWithData (wav.getData(), wav.getSize());
        }

        const juce::SpinLock::ScopedLockType sl (lock);
        if (loop) { loopBuf = std::move (b); loopPos = 0; looping = true; }
        else      { shotBuf = std::move (b); shotPos = 0; }
    }
    void stop() { const juce::SpinLock::ScopedLockType sl (lock); looping = false; }

    void processBlock (juce::AudioBuffer<float>& out, juce::MidiBuffer&) override
    {
        out.clear();
        bool hostPlaying = false; double ppq = 0;
        if (auto* ph = getPlayHead())
            if (auto pos = ph->getPosition())
            {
                if (auto t = pos->getBpm()) hostBpm = *t;
                if (auto q = pos->getPpqPosition()) ppq = *q;
                hostPlaying = pos->getIsPlaying();
            }

        const juce::SpinLock::ScopedTryLockType sl (lock);
        if (! sl.isLocked()) return;
        const double ratio = 44100.0 / getSampleRate();

        // Follow the song position while the DAW is playing
        if (looping && hostPlaying && hostBpm > 0 && loopBuf.getNumSamples() > 0)
            loopPos = std::fmod (juce::jmax (0.0, ppq) * 60.0 / hostBpm.load() * 44100.0, (double) loopBuf.getNumSamples());

        for (int i = 0; i < out.getNumSamples(); ++i)
        {
            float v = 0;
            if (looping && loopBuf.getNumSamples() > 0)
            {
                if (loopPos >= loopBuf.getNumSamples()) loopPos -= loopBuf.getNumSamples();
                v += loopBuf.getSample (0, (int) loopPos);
                loopPos += ratio;
            }
            if (shotPos < shotBuf.getNumSamples()) { v += shotBuf.getSample (0, (int) shotPos); shotPos += ratio; }
            for (int c = 0; c < out.getNumChannels(); ++c) out.setSample (c, i, v);
        }
    }

    juce::AudioProcessorEditor* createEditor() override;
    bool hasEditor() const override { return true; }
    const juce::String getName() const override { return "Shroom Quest FX"; }
    void prepareToPlay (double, int) override {}
    void releaseResources() override {}
    bool acceptsMidi() const override { return true; }
    bool producesMidi() const override { return false; }
    double getTailLengthSeconds() const override { return 2.0; }
    int getNumPrograms() override { return 1; }
    int getCurrentProgram() override { return 0; }
    void setCurrentProgram (int) override {}
    const juce::String getProgramName (int) override { return {}; }
    void changeProgramName (int, const juce::String&) override {}
    void getStateInformation (juce::MemoryBlock&) override {}
    void setStateInformation (const void*, int) override {}

    std::atomic<double> hostBpm { 0 };
    juce::File loopFile;

private:
    juce::SpinLock lock;
    juce::AudioBuffer<float> loopBuf, shotBuf;
    double loopPos = 0, shotPos = 0;
    bool looping = false;
};

struct DragBar : juce::Component
{
    Processor& p;
    bool dragging = false;
    explicit DragBar (Processor& pr) : p (pr) {}
    void paint (juce::Graphics& g) override
    {
        g.fillAll (juce::Colour (0xffffd23f));
        g.setColour (juce::Colour (0xff1d1650));
        g.setFont (18.0f);
        g.drawText ("Drag loop to your DAW (press Play loop first)", getLocalBounds(), juce::Justification::centred);
    }
    void mouseDrag (const juce::MouseEvent&) override
    {
        if (! dragging && p.loopFile.existsAsFile())
        {
            dragging = true;
            juce::DragAndDropContainer::performExternalDragDropOfFiles ({ p.loopFile.getFullPathName() }, false, this);
        }
    }
    void mouseUp (const juce::MouseEvent&) override { dragging = false; }
};

class Editor : public juce::AudioProcessorEditor, private juce::Timer
{
public:
    explicit Editor (Processor& pr) : AudioProcessorEditor (pr), p (pr), bar (pr), web (options())
    {
        addAndMakeVisible (web);
        addAndMakeVisible (bar);
        setResizable (true, true);
        setResizeLimits (800, 500, 1800, 1100);
        setSize (1200, 700);
        web.goToURL (juce::WebBrowserComponent::getResourceProviderRoot());
        startTimerHz (2);
    }
    void resized() override
    {
        auto r = getLocalBounds();
        bar.setBounds (r.removeFromBottom (44));
        web.setBounds (r);
    }

private:
    juce::WebBrowserComponent::Options options()
    {
        using Web = juce::WebBrowserComponent;
        return Web::Options()
            .withBackend (Web::Options::Backend::webview2)
            .withWinWebView2Options (Web::Options::WinWebView2()
                .withUserDataFolder (juce::File::getSpecialLocation (juce::File::tempDirectory).getChildFile ("ShroomQuestFXWeb")))
            .withNativeIntegrationEnabled()
            .withEventListener ("audio", [this] (const juce::var& v)
            {
                juce::MemoryOutputStream m;
                if (juce::Base64::convertFromBase64 (m, v["wav"].toString()))
                    p.setAudio (m.getMemoryBlock(), (bool) v["loop"]);
            })
            .withEventListener ("stop", [this] (const juce::var&) { p.stop(); })
            .withResourceProvider ([] (const juce::String&) -> std::optional<Web::Resource>
            {
                auto* d = reinterpret_cast<const std::byte*> (BinaryData::index_html);
                return Web::Resource { std::vector<std::byte> (d, d + BinaryData::index_htmlSize), "text/html" };
            });
    }
    void timerCallback() override
    {
        if (p.hostBpm > 0)
            web.evaluateJavascript ("window.setHostBpm && window.setHostBpm(" + juce::String (p.hostBpm.load()) + ")");
    }

    Processor& p;
    DragBar bar;
    juce::WebBrowserComponent web;
};

juce::AudioProcessorEditor* Processor::createEditor() { return new Editor (*this); }
juce::AudioProcessor* JUCE_CALLTYPE createPluginFilter() { return new Processor(); }
