# AI Collaboration Log: Headset UI Tweaks

**Project:** Native OpenXR hand-gesture app for Meta Quest 3  
**Review focus:** Iterating on the algorithm settings and live prediction UI  
**Implementation:** C++ OpenXR app using the sample's TinyUI / VRMenu framework; this interface is not authored in CSS.

## Design goals and iteration record

### 1. Add live algorithm feedback

**Request:** Show all seven algorithm outputs in a camera-following debug view, including `N/A` for methods not implemented, and lower the existing recorder panel by about one meter. Add delay information and a separate control panel.

**Design decision:** Keep the prediction view attached to the camera for visibility; put algorithm controls on a separate panel. The first version distinguished showing a result from running inference, although the requested behavior was for controls to operate both.

### 2. Reduce crowding and make results stable to scan

**Request:** Replace the oversized debug window with seven small boxes. Each box should have three stable lines (`ID`, `Result`, `Delay`) so changing values do not make the layout jump. Put settings on the left and use a smaller debug font (first 12, later 18).

**Design response:** Use fixed card geometry and aligned labels/values. Keep the result text in a consistent left-aligned position. Retain `N/A` for algorithms without an output implementation. The user evaluated readability in-headset, so font and panel size were tuned from their feedback rather than treated as abstract pixel values.

### 3. Place controls in space as a coherent panel

**Request:** Keep the settings panel stationary to the user's left, shift it farther left by about 0.5 m, angle it 30° toward the user, abbreviate method names, and use two columns. A later review clarified that the panel must rotate as a group: rotating each control independently caused overlap.

**Design response:** Apply a shared pose to the settings group so relative spacing survives rotation. Compact labels and arrange controls in two columns. Keep the debug cards camera-following. The settings panel is transparent, with its backing surface behind the controls.

### 4. Final visual calibration

**Request:** The settings background should have no color or sit behind the controls; debug text should be left-aligned. The user then confirmed the UI was good for now.

**Outcome recorded:** Settings background made transparent/behind controls, debug text left-aligned, and settings text sized to match the debug text. The updated app was built and installed on the Quest; prior checks also reported successful launch and PyTorch Lite model loading. The final layout was accepted by the user for now.

## Useful implementation lesson: TinyUI sizing

TinyUI surface dimensions are specified in texels, at approximately **500 texels per meter**. For example, a 400-texel-wide panel is about 0.8 m wide. Initial panels sized without converting texels to physical dimensions were too large and overlapped. Estimate the desired physical size first, convert to texels, then validate in the headset. Also rotate a grouped panel once instead of rotating each child control independently.

## Collaboration and design-method review

### What helped

- The user gave concrete, visual observations: overlap, relative scale, placement, angle, alignment, and readability. Those observations translated directly into layout constraints.
- Headset screenshots made problems inspectable; the user corrected an empty capture when the headset was asleep, allowing the review to continue from a valid image.
- Iteration moved from broad structure (separate panels) to geometry (scale and spacing), then typography and background treatment. This is an effective order for spatial UI work.
- The user's confirmation that the UI was good for now provided a clear stopping point for this design pass.

### What I should improve next time

- Preserve the exact control semantics from the request. A “toggle algorithm on/off” control should govern inference, not merely hide a card. Display visibility and inference state should be separate controls only if the design explicitly needs both.
- Validate physical panel dimensions and shared transforms before asking the user to review a build. A small table of target meters, converted texels, and final placement would have caught the first oversized layout sooner.
- Ask for a headset screenshot after each meaningful geometry change, and verify the capture is awake/non-empty before presenting it.
- Report exactly what is implemented and tested. A successful build or model-load log confirms those checks, but does not prove visual spacing; explicitly distinguish device/build checks from user-validated appearance.
- Keep the review artifact focused on decisions and outcomes instead of embedding long progress-message transcripts. This document is intended to support reflection on the design process.

## Technical answer: how the UI is written

The headset interface is native C++ built with OpenXR and the project's TinyUI / VRMenu components. It is not HTML/CSS. Layout comes from panel geometry, poses, transforms, text settings, and UI objects in the app's C++ code.
