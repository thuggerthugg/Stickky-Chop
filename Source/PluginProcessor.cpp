#include "PluginProcessor.h"
#include "PluginEditor.h"
#include <cmath>

StickkyChopAudioProcessor::StickkyChopAudioProcessor()
    : AudioProcessor (BusesProperties().withInput  ("Input",  juce::AudioChannelSet::stereo(), true)
                                       .withOutput ("Output", juce::AudioChannelSet::stereo(), true))
{
    phoneFx.p1.store (0.5f);     phoneFx.p2.store (0.0f);    phoneFx.enabled.store (false);
    chorusFx.p1.store (0.35f);   chorusFx.p2.store (0.0f);   chorusFx.enabled.store (false);
    reverseFx.p1.store (0.35f);  reverseFx.p2.store (0.0f);  reverseFx.enabled.store (false);
    tremoloFx.p1.store (0.5f);   tremoloFx.p2.store (0.0f);  tremoloFx.enabled.store (false);
    tapeStopFx.p1.store (0.35f); tapeStopFx.p2.store (0.0f); tapeStopFx.enabled.store (false);
}

bool StickkyChopAudioProcessor::isBusesLayoutSupported (const BusesLayout& layouts) const
{
    const auto& mainIn  = layouts.getMainInputChannelSet();
    const auto& mainOut = layouts.getMainOutputChannelSet();
    if (mainOut != juce::AudioChannelSet::mono() && mainOut != juce::AudioChannelSet::stereo())
        return false;
    return mainIn == mainOut;
}

void StickkyChopAudioProcessor::prepareToPlay (double sampleRate, int samplesPerBlock)
{
    currentSampleRate = sampleRate > 0.0 ? sampleRate : 44100.0;

    const int maxCapture = (int) (currentSampleRate * 16.0);
    captureBuffer.setSize (2, maxCapture);
    captureBuffer.clear();
    previewBuffer.setSize (2, maxCapture);
    previewBuffer.clear();
    captureWriteL.reserve ((size_t) maxCapture);
    captureWriteR.reserve ((size_t) maxCapture);

    juce::dsp::ProcessSpec spec { currentSampleRate, (juce::uint32) juce::jmax (1, samplesPerBlock), 1 };
    phoneBpL.prepare (spec);
    phoneBpR.prepare (spec);
    phoneBpL.setType (juce::dsp::StateVariableTPTFilterType::bandpass);
    phoneBpR.setType (juce::dsp::StateVariableTPTFilterType::bandpass);
    phoneBpL.setResonance (1.35f);
    phoneBpR.setResonance (1.35f);

    const int delayLen = (int) (currentSampleRate * 0.15) + 4;
    chorusDelayBuf.setSize (2, delayLen);
    chorusDelayBuf.clear();
    chorusWriteIdx = 0;

    const int revLen = (int) (currentSampleRate * 2.5) + 4;
    revTailBuf.setSize (2, revLen);
    revTailBuf.clear();
    revWriteIdx = 0;
}

int StickkyChopAudioProcessor::getRateDenominator() const noexcept
{
    static constexpr int denoms[6] = { 4, 8, 16, 32, 64, 2 };
    return denoms[juce::jlimit (0, 5, rateIndex.load())];
}

double StickkyChopAudioProcessor::getStepSamples (double bpm) const noexcept
{
    const double safeBpm = juce::jmax (40.0, bpm);
    const double beatsPerSec = safeBpm / 60.0;
    const double denom = (double) getRateDenominator();
    return juce::jmax (64.0, ((4.0 / denom) / beatsPerSec) * currentSampleRate);
}

double StickkyChopAudioProcessor::getPlayheadNorm() const noexcept
{
    const int len = capturedLength.load();
    if (len <= 0) return 0.0;
    return juce::jlimit (0.0, 1.0, playPosSamples / (double) len);
}

void StickkyChopAudioProcessor::setRecording (bool shouldRecord)
{
    if (shouldRecord)
    {
        previewing.store (false);
        captureWriteL.clear();
        captureWriteR.clear();
        recording.store (true);
    }
    else if (recording.exchange (false))
    {
        pendingFinalizeCapture.store (true);
    }
}

void StickkyChopAudioProcessor::setPreviewing (bool shouldPreview)
{
    if (shouldPreview && recording.exchange (false))
        pendingFinalizeCapture.store (true);

    if (shouldPreview && capturedLength.load() > 0)
    {
        playPosSamples = selStartNorm.load() * (double) capturedLength.load();
        stutterPhaseSamples = 0.0;
        stutterRepeatCount = 0;
        tapeStopSpeed = 1.0;
        previewing.store (true);
    }
    else
    {
        previewing.store (false);
    }
}

void StickkyChopAudioProcessor::stopAll()
{
    if (recording.exchange (false))
        pendingFinalizeCapture.store (true);
    previewing.store (false);
    tapeStopSpeed = 1.0;
}

void StickkyChopAudioProcessor::setSelection (double startNorm, double endNorm)
{
    auto a = juce::jlimit (0.0, 1.0, startNorm);
    auto b = juce::jlimit (0.0, 1.0, endNorm);
    if (b < a) std::swap (a, b);
    if (b - a < 0.03) b = juce::jmin (1.0, a + 0.03);
    selStartNorm.store (a);
    selEndNorm.store (b);
}

void StickkyChopAudioProcessor::finalizeCapture()
{
    if (! pendingFinalizeCapture.exchange (false))
        return;

    const int n = (int) captureWriteL.size();
    if (n <= 0)
    {
        capturedLength.store (0);
        return;
    }

    const int clamped = juce::jmin (n, captureBuffer.getNumSamples());
    captureBuffer.clear();
    captureBuffer.copyFrom (0, 0, captureWriteL.data(), clamped);
    if (captureBuffer.getNumChannels() > 1)
        captureBuffer.copyFrom (1, 0, captureWriteR.data(), clamped);

    previewBuffer.clear();
    previewBuffer.copyFrom (0, 0, captureBuffer, 0, 0, clamped);
    previewBuffer.copyFrom (1, 0, captureBuffer, 1, 0, clamped);

    capturedLength.store (clamped);
    playPosSamples = selStartNorm.load() * (double) clamped;
}

void StickkyChopAudioProcessor::applyFxChain (juce::AudioBuffer<float>& buf, double bpm, bool isPreview)
{
    const int numSamples = buf.getNumSamples();
    auto* outL = buf.getWritePointer (0);
    auto* outR = buf.getNumChannels() > 1 ? buf.getWritePointer (1) : nullptr;

    if (phoneFx.enabled.load())
    {
        const float tone = phoneFx.p1.load();
        const float mix  = phoneFx.p2.load();
        const float freq = juce::jmap (tone, 0.0f, 1.0f, 450.0f, 2800.0f);
        phoneBpL.setCutoffFrequency (freq);
        phoneBpR.setCutoffFrequency (freq);

        for (int i = 0; i < numSamples; ++i)
        {
            const float dryL = outL[i];
            const float wetL = phoneBpL.processSample (0, dryL) * 2.2f;
            outL[i] = dryL * (1.0f - mix) + wetL * mix;
            if (outR != nullptr)
            {
                const float dryR = outR[i];
                const float wetR = phoneBpR.processSample (0, dryR) * 2.2f;
                outR[i] = dryR * (1.0f - mix) + wetR * mix;
            }
        }
    }

    if (chorusFx.enabled.load())
    {
        const float depth = chorusFx.p1.load();
        const float mix   = chorusFx.p2.load();
        const int bufLen  = chorusDelayBuf.getNumSamples();
        auto* dL = chorusDelayBuf.getWritePointer (0);
        auto* dR = chorusDelayBuf.getWritePointer (1);

        for (int i = 0; i < numSamples; ++i)
        {
            const float lfoL = 0.5f + 0.5f * std::sin ((float) chorusLfoPhase);
            const float lfoR = 0.5f + 0.5f * std::sin ((float) chorusLfoPhase + 1.57f);
            chorusLfoPhase += 2.0 * juce::MathConstants<double>::pi * 1.4 / currentSampleRate;

            const float delaySampL = (0.012f + depth * 0.020f * lfoL) * (float) currentSampleRate;
            const float delaySampR = (0.014f + depth * 0.020f * lfoR) * (float) currentSampleRate;

            const float dryL = outL[i];
            const float dryR = outR != nullptr ? outR[i] : dryL;

            dL[chorusWriteIdx] = dryL;
            dR[chorusWriteIdx] = dryR;

            int rL = chorusWriteIdx - (int) delaySampL; if (rL < 0) rL += bufLen;
            int rR = chorusWriteIdx - (int) delaySampR; if (rR < 0) rR += bufLen;

            outL[i] = dryL * (1.0f - mix) + dL[rL] * mix;
            if (outR != nullptr)
                outR[i] = dryR * (1.0f - mix) + dR[rR] * mix;

            chorusWriteIdx = (chorusWriteIdx + 1) % bufLen;
        }
    }

    if (reverseFx.enabled.load())
    {
        const float lenNorm = reverseFx.p1.load();
        const float level   = reverseFx.p2.load();
        const int tailSamples = juce::jlimit (2048, revTailBuf.getNumSamples() - 1,
                                              (int) ((0.25 + lenNorm * 1.75) * (60.0 / bpm) * currentSampleRate));
        auto* rL = revTailBuf.getWritePointer (0);
        auto* rR = revTailBuf.getWritePointer (1);

        for (int i = 0; i < numSamples; ++i)
        {
            const float inL = outL[i];
            const float inR = outR != nullptr ? outR[i] : inL;
            rL[revWriteIdx] = inL;
            rR[revWriteIdx] = inR;

            int revIdx = revWriteIdx - (tailSamples - (revReadCounter % tailSamples));
            if (revIdx < 0) revIdx += revTailBuf.getNumSamples();

            outL[i] = inL + rL[revIdx] * level * 0.7f;
            if (outR != nullptr)
                outR[i] = inR + rR[revIdx] * level * 0.7f;

            revWriteIdx = (revWriteIdx + 1) % revTailBuf.getNumSamples();
            revReadCounter++;
        }
    }

    if (tremoloFx.enabled.load())
    {
        const float rateHz = juce::jmap (tremoloFx.p1.load(), 0.0f, 1.0f, 1.0f, 14.0f);
        const float depth  = tremoloFx.p2.load();
        for (int i = 0; i < numSamples; ++i)
        {
            const float mod = 1.0f - depth * 0.5f * (0.5f + 0.5f * std::sin ((float) tremoloPhase));
            tremoloPhase += 2.0 * juce::MathConstants<double>::pi * rateHz / currentSampleRate;
            outL[i] *= mod;
            if (outR != nullptr) outR[i] *= mod;
        }
    }

    const float panVal = pan.load();
    const float gainL = std::cos ((panVal + 1.0f) * 0.25f * juce::MathConstants<float>::pi);
    const float gainR = std::sin ((panVal + 1.0f) * 0.25f * juce::MathConstants<float>::pi);
    for (int i = 0; i < numSamples; ++i)
    {
        outL[i] *= gainL * (isPreview ? 1.0f : 1.0f);
        if (outR != nullptr) outR[i] *= gainR;
    }
}

void StickkyChopAudioProcessor::processBlock (juce::AudioBuffer<float>& buffer, juce::MidiBuffer&)
{
    juce::ScopedNoDenormals noDenormals;

    double bpm = manualBpm.load();
    if (autoSync.load())
    {
        if (auto* ph = getPlayHead())
            if (auto pos = ph->getPosition())
                if (pos->getBpm().hasValue() && *pos->getBpm() > 20.0)
                    bpm = *pos->getBpm();
    }
    effectiveBpm.store (bpm);

    finalizeCapture();

    const int numSamples = buffer.getNumSamples();
    const int numCh = buffer.getNumChannels();
    auto* outL = buffer.getWritePointer (0);
    auto* outR = numCh > 1 ? buffer.getWritePointer (1) : nullptr;

    if (recording.load())
    {
        const int maxCap = captureBuffer.getNumSamples();
        for (int i = 0; i < numSamples && (int) captureWriteL.size() < maxCap; ++i)
        {
            captureWriteL.push_back (outL[i]);
            captureWriteR.push_back (outR != nullptr ? outR[i] : outL[i]);
        }
    }

    const int capLen = capturedLength.load();
    const float amount = stutterAmount.load();
    const int maxRepeats = repeats.load();
    const double stepSamples = getStepSamples (bpm);
    const float fadeGain = fadeIn.load();
    const bool isRiser = (getEngineTab() == EngineTab::Riser);

    if (previewing.load() && capLen > 0)
    {
        const int selStart = (int) (selStartNorm.load() * capLen);
        const int selEnd   = juce::jmax (selStart + 128, (int) (selEndNorm.load() * capLen));
        const int selLen   = juce::jmax (128, selEnd - selStart);
        const auto* capL   = captureBuffer.getReadPointer (0);
        const auto* capR   = captureBuffer.getNumChannels() > 1 ? captureBuffer.getReadPointer (1) : capL;

        const bool tapeOn = tapeStopFx.enabled.load();
        const float diveMix = tapeStopFx.p2.load();

        for (int i = 0; i < numSamples; ++i)
        {
            if (tapeOn && diveMix > 0.001f)
                tapeStopSpeed = juce::jmax (0.06, tapeStopSpeed - (0.00004 + tapeStopFx.p1.load() * 0.00025));
            else
                tapeStopSpeed += (1.0 - tapeStopSpeed) * 0.02;

            double readIdx = playPosSamples;
            float env = 1.0f;

            if (isRiser)
            {
                const float posNorm = juce::jlimit (0.0f, 1.0f, (float) (playPosSamples - selStart) / (float) selLen);
                env = juce::jmap (riseAmount.load(), 0.0f, 1.0f, 1.0f, 0.15f + 0.85f * (posNorm * posNorm));
            }
            else if (amount > 0.02f)
            {
                const double localPhase = std::fmod (stutterPhaseSamples, stepSamples);
                const double frac = localPhase / stepSamples;
                const double sliceOffset = (double) (stutterRepeatCount % juce::jmax (1, maxRepeats)) * stepSamples;
                readIdx = (double) selStart + std::fmod (sliceOffset + localPhase, (double) selLen);

                if (fadeGain > 0.001f)
                    env = juce::jlimit (0.0f, 1.0f, (float) (frac / (0.05 + fadeGain * 0.45)));

                stutterPhaseSamples += tapeStopSpeed;
                if (stutterPhaseSamples >= stepSamples)
                {
                    stutterPhaseSamples -= stepSamples;
                    stutterRepeatCount++;
                }
            }

            const int i0 = juce::jlimit (0, capLen - 1, (int) readIdx);
            const int i1 = juce::jmin (capLen - 1, i0 + 1);
            const float t = (float) (readIdx - (double) i0);

            const float sL = capL[i0] + t * (capL[i1] - capL[i0]);
            const float sR = capR[i0] + t * (capR[i1] - capR[i0]);

            const int mode = chopMode.load();
            const float dryMix = (mode == 0) ? 0.0f : (mode == 1 ? 0.35f : 0.25f);
            outL[i] = outL[i] * dryMix + sL * env * (1.0f - dryMix * 0.5f);
            if (outR != nullptr)
                outR[i] = outR[i] * dryMix + sR * env * (1.0f - dryMix * 0.5f);

            playPosSamples += tapeStopSpeed;
            if (playPosSamples >= (double) selEnd)
                playPosSamples = (double) selStart;
        }
    }

    applyFxChain (buffer, bpm, previewing.load());

    if (capLen > 0)
    {
        const int selStart = (int) (selStartNorm.load() * capLen);
        const int selEnd   = juce::jmax (selStart + 1, (int) (selEndNorm.load() * capLen));
        const int copyLen  = juce::jmin (numSamples, selEnd - selStart);
        previewBuffer.copyFrom (0, selStart, buffer, 0, 0, copyLen);
        if (previewBuffer.getNumChannels() > 1 && numCh > 1)
            previewBuffer.copyFrom (1, selStart, buffer, 1, 0, copyLen);
    }
}

juce::File StickkyChopAudioProcessor::exportSelectionToTempWav()
{
    const int len = capturedLength.load();
    auto tempFile = juce::File::getSpecialLocation (juce::File::tempDirectory)
                        .getChildFile ("StickkyChop_Preview.wav");
    if (len <= 0) return tempFile;

    const int selStart = juce::jlimit (0, len - 1, (int) (selStartNorm.load() * len));
    const int selEnd   = juce::jlimit (selStart + 1, len, (int) (selEndNorm.load() * len));
    const int sliceLen = selEnd - selStart;

    tempFile.deleteFile();
    juce::WavAudioFormat wavFormat;
    if (auto stream = tempFile.createOutputStream())
    {
        std::unique_ptr<juce::AudioFormatWriter> writer (
            wavFormat.createWriterFor (stream.get(), currentSampleRate, 2, 24, {}, 0));
        if (writer != nullptr)
        {
            stream.release();
            juce::AudioBuffer<float> slice (2, sliceLen);
            slice.copyFrom (0, 0, previewBuffer, 0, selStart, sliceLen);
            slice.copyFrom (1, 0, previewBuffer, 1, selStart, sliceLen);
            writer->writeFromAudioSampleBuffer (slice, 0, sliceLen);
        }
    }
    return tempFile;
}

void StickkyChopAudioProcessor::getStateInformation (juce::MemoryBlock& destData)
{
    juce::ValueTree state ("StickkyChopState");
    state.setProperty ("tab", engineTab.load(), nullptr);
    state.setProperty ("autoSync", autoSync.load(), nullptr);
    state.setProperty ("manualBpm", manualBpm.load(), nullptr);
    state.setProperty ("chopMode", chopMode.load(), nullptr);
    state.setProperty ("repeats", repeats.load(), nullptr);
    state.setProperty ("rateIndex", rateIndex.load(), nullptr);
    state.setProperty ("fadeIn", fadeIn.load(), nullptr);
    state.setProperty ("pan", pan.load(), nullptr);
    state.setProperty ("stutterAmount", stutterAmount.load(), nullptr);
    state.setProperty ("riseLength", riseLength.load(), nullptr);
    state.setProperty ("riseAmount", riseAmount.load(), nullptr);
    state.setProperty ("phoneEn", phoneFx.enabled.load(), nullptr);
    state.setProperty ("phoneTone", phoneFx.p1.load(), nullptr);
    state.setProperty ("phoneMix", phoneFx.p2.load(), nullptr);
    state.setProperty ("chorusEn", chorusFx.enabled.load(), nullptr);
    state.setProperty ("chorusDepth", chorusFx.p1.load(), nullptr);
    state.setProperty ("chorusMix", chorusFx.p2.load(), nullptr);
    state.setProperty ("revEn", reverseFx.enabled.load(), nullptr);
    state.setProperty ("revLen", reverseFx.p1.load(), nullptr);
    state.setProperty ("revLvl", reverseFx.p2.load(), nullptr);
    state.setProperty ("tremEn", tremoloFx.enabled.load(), nullptr);
    state.setProperty ("tremRate", tremoloFx.p1.load(), nullptr);
    state.setProperty ("tremDepth", tremoloFx.p2.load(), nullptr);

    juce::MemoryOutputStream mos (destData, true);
    state.writeToStream (mos);
}

void StickkyChopAudioProcessor::setStateInformation (const void* data, int sizeInBytes)
{
    auto state = juce::ValueTree::readFromData (data, (size_t) sizeInBytes);
    if (! state.isValid()) return;

    engineTab.store ((int) state.getProperty ("tab", 0));
    autoSync.store ((bool) state.getProperty ("autoSync", true));
    manualBpm.store ((double) state.getProperty ("manualBpm", 142.0));
    chopMode.store ((int) state.getProperty ("chopMode", 0));
    repeats.store ((int) state.getProperty ("repeats", 4));
    rateIndex.store ((int) state.getProperty ("rateIndex", 0));
    fadeIn.store ((float) state.getProperty ("fadeIn", 0.0f));
    pan.store ((float) state.getProperty ("pan", 0.0f));
    stutterAmount.store ((float) state.getProperty ("stutterAmount", 0.65f));
    riseLength.store ((float) state.getProperty ("riseLength", 0.5f));
    riseAmount.store ((float) state.getProperty ("riseAmount", 0.7f));
    phoneFx.enabled.store ((bool) state.getProperty ("phoneEn", false));
    phoneFx.p1.store ((float) state.getProperty ("phoneTone", 0.5f));
    phoneFx.p2.store ((float) state.getProperty ("phoneMix", 0.0f));
    chorusFx.enabled.store ((bool) state.getProperty ("chorusEn", false));
    chorusFx.p1.store ((float) state.getProperty ("chorusDepth", 0.35f));
    chorusFx.p2.store ((float) state.getProperty ("chorusMix", 0.0f));
    reverseFx.enabled.store ((bool) state.getProperty ("revEn", false));
    reverseFx.p1.store ((float) state.getProperty ("revLen", 0.35f));
    reverseFx.p2.store ((float) state.getProperty ("revLvl", 0.0f));
    tremoloFx.enabled.store ((bool) state.getProperty ("tremEn", false));
    tremoloFx.p1.store ((float) state.getProperty ("tremRate", 0.5f));
    tremoloFx.p2.store ((float) state.getProperty ("tremDepth", 0.0f));
}

juce::AudioProcessorEditor* StickkyChopAudioProcessor::createEditor()
{
    return new StickkyChopAudioProcessorEditor (*this);
}

juce::AudioProcessor* JUCE_CALLTYPE createPluginFilter()
{
    return new StickkyChopAudioProcessor();
}