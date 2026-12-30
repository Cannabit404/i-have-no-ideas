/**
 * Vst3LoadTest - diagnostic host that loads a VST3 file through JUCE's own
 * VST3 format and reports exactly what goes wrong (or that it works).
 *
 * Usage: Vst3LoadTest [path\to\plugin.vst3]
 */

#include <juce_audio_processors/juce_audio_processors.h>

#include <atomic>
#include <iostream>

namespace
{
//==============================================================================
class ConsoleLogger : public juce::Logger
{
public:
    void logMessage (const juce::String& message) override
    {
        std::cout << "[JUCE] " << message.toStdString() << std::endl;
    }
};

ConsoleLogger logger;

//==============================================================================
// Safety net: stop the dispatch loop if plugin creation never finishes.
class StopTimeoutTimer : public juce::Timer
{
public:
    StopTimeoutTimer (std::atomic<bool>& doneFlagIn, juce::MessageManager* managerIn)
        : doneFlag (doneFlagIn), manager (managerIn)
    {
    }

    void timerCallback() override
    {
        if (! doneFlag.load())
        {
            std::cout << "\nRESULT: TIMEOUT - plugin creation never completed\n";
            manager->stopDispatchLoop();
        }
    }

private:
    std::atomic<bool>& doneFlag;
    juce::MessageManager* manager;
};
} // namespace

int main (int argc, char* argv[])
{
    juce::Logger::setCurrentLogger (&logger);

    const juce::String pluginPath =
        argc > 1 ? juce::String (juce::CharPointer_UTF8 (argv[1]))
                 : juce::String ("C:/Program Files/Common Files/VST3/I Have No Ideas.vst3");

    std::cout << "Loading: " << pluginPath.toStdString() << "\n\n";

    juce::AudioPluginFormatManager formats;
    juce::addHeadlessDefaultFormatsToManager (formats);

    juce::AudioPluginFormat* vst3Format = nullptr;
    for (auto* format : formats.getFormats())
    {
        if (format->getName().containsIgnoreCase ("VST3"))
            vst3Format = format;
    }

    if (vst3Format == nullptr)
    {
        std::cerr << "ERROR: no VST3 format available\n";
        return 1;
    }

    // ------------------------------------------------------------------
    // 1. Can JUCE even see the plugin types inside the file?
    // ------------------------------------------------------------------
    juce::OwnedArray<juce::PluginDescription> descriptions;
    vst3Format->findAllTypesForFile (descriptions, pluginPath);

    std::cout << "Plugin types found in file: " << descriptions.size() << "\n";
    if (descriptions.isEmpty())
    {
        std::cerr << "RESULT: FILE NOT RECOGNISED as a VST3 (or no components inside)\n";
        return 2;
    }

    for (auto* description : descriptions)
        std::cout << "  - " << description->name.toStdString()
                  << "  |  " << description->fileOrIdentifier.toStdString() << "\n";

    const auto* description = descriptions[0];

    // ------------------------------------------------------------------
    // 2. Instantiate it (async - VST3 needs a non-message thread)
    // ------------------------------------------------------------------
    std::atomic<bool> finished { false };
    int exitCode = 3;

    auto* messageManager = juce::MessageManager::getInstance();
    StopTimeoutTimer timeoutTimer (finished, messageManager);

    vst3Format->createPluginInstanceAsync (*description, 44100.0, 512,
        [&] (std::unique_ptr<juce::AudioPluginInstance> instance, const juce::String& errorMessage)
        {
            if (instance == nullptr)
            {
                std::cout << "\nRESULT: LOAD FAILED\n" << errorMessage.toStdString() << "\n";
                exitCode = 4;
            }
            else
            {
                std::cout << "\nRESULT: LOAD OK\n";
                std::cout << "  name:           " << instance->getName().toStdString() << "\n";
                std::cout << "  isMidiEffect:   " << instance->isMidiEffect() << "\n";
                std::cout << "  acceptsMidi:    " << instance->acceptsMidi() << "\n";
                std::cout << "  producesMidi:   " << instance->producesMidi() << "\n";
                std::cout << "  audio in/out:   " << instance->getTotalNumInputChannels()
                          << " / " << instance->getTotalNumOutputChannels() << "\n";

                const auto& layout = instance->getBusesLayout();
                std::cout << "  buses:          " << layout.inputBuses.size() << " in / "
                          << layout.outputBuses.size() << " out\n";

                exitCode = 0;
            }

            finished.store (true);
            juce::MessageManager::getInstance()->stopDispatchLoop();
        });

    // Pump the message loop until the callback stops it (20 s safety timeout).
    timeoutTimer.startTimer (20000);
    messageManager->runDispatchLoop();
    timeoutTimer.stopTimer();

    return finished.load() ? exitCode : 5;
}