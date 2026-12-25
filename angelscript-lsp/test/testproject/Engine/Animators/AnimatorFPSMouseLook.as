shared class AnimatorFPSMouseLook : Animator
{
    // Constants
    float PI = 3.14159;
    float RADTODEG = 360.0 / (PI * 2.0);
    float DEGTORAD = PI / 180.0;

    // Last mouse delta
    vector2di lmd;

    // Configuration
    float sensitivityX = 0.15f; // degrees per pixel
    float sensitivityY = 0.15f; // degrees per pixel
    bool invertY = false;
    float minPitch = -84.0f;
    float maxPitch = 8.0f;

    // Runtime
    bool enabled = true;
    uint lastTimeMs = 0;

    // Forward-authoritative state
    float pitch = 0.0f;
    float yaw = 0.0f;

    AnimatorFPSMouseLook(ISceneNode@ node)
    {
        /*
        if (node !is null)
        {
            ICameraSceneNode@ cam = cast<ICameraSceneNode@>(node);
            if (cam !is null)
            {
                vector3df fwd = cam.getForward();
                pitch = asin(fwd.Y) * RADTODEG;
                yaw   = atan2(fwd.X, fwd.Z) * RADTODEG;
            }
            else
            {
                vector3df rot = node.getRotation();
                pitch = rot.X;
                yaw   = rot.Y;
            }
        }
        else
        {
            vector3df rot = node.getRotation();
            pitch = rot.X;
            yaw   = rot.Y;
        }
        */
    }

    void animate(ISceneNode@ node, uint timeMs)
    {
        if (!enabled || node is null)
            return;

        // Ensure mouse is captured
        if (!InputHandler::GetMouseCaptureState())
        {
            InputHandler::SetMouseCaptureState(true);
            lastTimeMs = timeMs;
            return;
        }

        vector2di md = InputHandler::MouseDelta();
        if (md.X == 0 && md.Y == 0)
        {
            lastTimeMs = timeMs;
            return;
        }

        float dx = float(md.X) * sensitivityX;
        float dy = float(md.Y) * sensitivityY;

        if (invertY)
            dy = -dy;

        // Accumulate yaw/pitch
        yaw   += dx;
        pitch -= dy;
        pitch = clamp(pitch, minPitch, maxPitch);

        // Recompute forward vector
        vector3df forward;
        forward.X = cos(pitch * DEGTORAD) * sin(yaw * DEGTORAD);
        forward.Y = sin(pitch * DEGTORAD);
        forward.Z = cos(pitch * DEGTORAD) * cos(yaw * DEGTORAD);
        forward = forward.normalize();

        /*
        ICameraSceneNode@ cam = cast<ICameraSceneNode@>(node);
        if (cam !is null)
        {
            cam.setForward(forward);
        }

        // Update rotation for informational purposes
        node.setRotation(vector3df(pitch, yaw, 0.0f));
        */
        lastTimeMs = timeMs;
    }

    void serialize(FlaceSerializer@) {}
    void deserialize(FlaceDeserializer@) {}

    AnimatorFPSMouseLook@ createClone()
    {
        AnimatorFPSMouseLook@ a = AnimatorFPSMouseLook(null);
        a.sensitivityX = sensitivityX;
        a.sensitivityY = sensitivityY;
        a.invertY = invertY;
        a.minPitch = minPitch;
        a.maxPitch = maxPitch;
        a.enabled = enabled;
        a.pitch = pitch;
        a.yaw = yaw;
        return a;
    }
}

