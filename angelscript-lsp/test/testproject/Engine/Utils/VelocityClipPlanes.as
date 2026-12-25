shared class VelocityClipPlanes
{
    VelocityClipPlanes(const vector3df &in velocity, int maxPlanes = 5)
    {
        OriginalVelocity = velocity;
        BumpVelocity = velocity;
        Planes.resize(maxPlanes);
        Max = maxPlanes;
    }

    int Max;

    void StartBump(const vector3df &in velocity)
    {
        BumpVelocity = velocity;
        Count = 0;
    }

    bool TryAdd(const vector3df &in normal, vector3df &out velocity, float bounce = 0.0f)
    {
        if (Count >= Max)
        {
            velocity = vector3df(0);
            return false;
        }
        Planes[Count++] = normal;

        vector3df clipped;
        bool found = false;
        for (int i = 0; i < Count; ++i)
        {
            clipped = ClipVelocity(BumpVelocity, Planes[i], 1.0f + (Count == 1 ? bounce : 0.0f));
            bool clear = true;
            for (int j = 0; j < Count; ++j)
            {
                if (j != i && clipped.dotProduct(Planes[j]) < -0.00001f)
                {
                    clear = false;
                    break;
                }
            }
            if (clear)
            {
                found = true;
                break;
            }
        }

        if (!found && Count == 2)
        {
            vector3df crease = Planes[0].crossProduct(Planes[1]);
            if (crease.getLengthSQ() > 0.000001f)
            {
                crease.normalize();
                clipped = crease * crease.dotProduct(BumpVelocity);
                found = true;
            }
        }
        if (!found || clipped.dotProduct(OriginalVelocity) <= 0.0f)
            clipped = vector3df(0);
        velocity = clipped;
        return found;
    }

    vector3df ClipVelocity(const vector3df &in velocity, const vector3df &in normal, float overbounce = 1.0f)
    {
        vector3df result = velocity - normal * (velocity.dotProduct(normal) * overbounce);
        float intoPlane = result.dotProduct(normal);
        if (intoPlane < 0.0f)
            result -= normal * intoPlane;
        return result;
    }

    private vector3df OriginalVelocity;
    private vector3df BumpVelocity;
    private array<vector3df> Planes;
    private int Count = 0;
}
